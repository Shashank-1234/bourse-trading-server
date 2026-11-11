# Bourse Trading Server

Bourse is a course-lab exchange server in C. It accepts concurrent TCP
clients, lets traders log in, manage account balance/inventory, post buy and
sell limit orders, cancel pending orders, and receive synchronous responses
plus asynchronous ticker notifications.

The repo holds two servers that speak the same protocol and share the same
order-book logic:

1. **Thread-per-connection (the original).** POSIX threads, blocking
   `read()`/`write()`, mutexes and semaphores.
2. **io_uring event loop (`uring/`).** One thread, batched and
   exception-less syscalls in the style of FlexSC (Soares & Stumm, OSDI 2010).

Both run under one Docker harness with a load generator, a stress suite and
a FlexSC-style benchmark. At 64 concurrent clients the io_uring server serves
**10× the requests per second** with **about 5,000× fewer syscalls per
request** (14,859 vs. 1,477 req/s, 1 core). Full numbers:
[before.md](before.md) (original) and [after.md](after.md) (io_uring).

## What This Project Demonstrates

- POSIX thread creation, detached client service threads, and a matchmaker worker thread.
- Mutex-protected shared state across accounts, traders, client registry, and exchange order book.
- Semaphore-based coordination for matchmaker wakeups and clean shutdown waiting.
- Recursive trader mutexes, following the assignment's warning about same-object self-calls.
- Manual reference counting for trader session objects stored in pending orders.
- TCP packet framing with a fixed binary header and optional length-prefixed payload.
- Network byte order handling with `htons`, `htonl`, `ntohs`, and `ntohl`.
- Graceful client shutdown using a client registry and `shutdown(fd, SHUT_RD)`.
- An io_uring rewrite: submission batching, SQPOLL with a pinned kernel
  thread, multishot accept, per-connection output coalescing, and slow-client
  backpressure.
- Measurement: a stress suite with ASan/UBSan/TSan, `perf` syscall
  tracepoints, and a benchmark grid over cores × clients.

## Repository Layout

| Path | What it is |
|---|---|
| `ORIGINAL_IMPLEMENTATION/shsagiraju-master-hw5/hw5/` | The complete thread-per-connection server and its Criterion tests. **This is the baseline.** |
| `src/`, `include/` | An earlier snapshot of the same server. It crashes under concurrent load (double `trader_unref`, see [stress/REPORT.md](stress/REPORT.md)). |
| `uring/` | The io_uring server. `account.c` and the headers are byte-identical to the original; `exchange.c` and `trader.c` keep the same algorithm without locks; `main.c` is the event loop. |
| `stress/` | `loadgen.c` (C load generator), `suite.py` (correctness/robustness/sanitizer suite), `flexsc_bench.py` + `syscall_bench.c` (FlexSC metrics), `make_tables.py`. |
| `Dockerfile`, `docker-compose.yml`, `docker/build.sh` | Builds every tree in release, ASan and TSan variants. |
| `before.md`, `after.md`, `stress/REPORT.md` | Measured results and the code-review findings. |

## Architecture

### Shared core

Both servers are built from the same three modules. Only the I/O and
threading model around them differs.

| Module | Holds | API |
|---|---|---|
| `account.c` | Up to 64 named accounts: balance and inventory. Accounts persist across logins. | `account_lookup`, `account_increase/decrease_balance`, `..._inventory`, `account_get_status` |
| `trader.c` | Logged-in sessions: one `TRADER` per connection, bound to an account. | `trader_login/logout`, `trader_send_packet`, `trader_broadcast_packet`, `trader_ref/unref` |
| `exchange.c` | The order book: two unsorted linked lists (buys and sells), the last trade price, and the matching rule. | `exchange_post_buy/sell`, `exchange_cancel`, `exchange_get_status` |

A request flows the same way in both servers:

```text
bytes from socket ─► parse 12-byte header + payload ─► login state machine
   ─► account / exchange call ─► ACK or NACK to the sender
   ─► POSTED / CANCELED broadcast to every logged-in trader
   ─► matching pass ─► BOUGHT to buyer, SOLD to seller, TRADED to everyone
```

That broadcast step dominates the cost. Each request produces about one
notification per connected client, so per-request work grows with the client
count.

### Server 1: thread-per-connection (the original)

```text
                    ┌──────────────────────────────┐
  TCP clients ────► │ main thread: accept() loop   │  SIGHUP → terminate()
                    └──────────────┬───────────────┘
                                   │ pthread_create (detached), one per client
          ┌────────────────────────┼────────────────────────┐
          ▼                        ▼                        ▼
   ┌─────────────┐          ┌─────────────┐          ┌─────────────┐
   │ client thr 1│          │ client thr 2│   ...    │ client thr N│
   │ blocking    │          │ read() loop │          │             │
   │ read()      │          │             │          │             │
   └──────┬──────┘          └──────┬──────┘          └──────┬──────┘
          │ lock                   │ lock                   │ lock
          ▼                        ▼                        ▼
   ┌────────────────────────────────────────────────────────────────┐
   │ accounts (per-account mutex)  traders (registry mutex +        │
   │ exchange (exchange mutex)     recursive per-trader mutex)      │
   └───────────────────────────────┬────────────────────────────────┘
                                   │ sem_post on every order change
                                   ▼
                    ┌──────────────────────────────┐
                    │ matchmaker thread            │──► write() to buyer,
                    │ sem_wait → match best bid vs │    seller, and every
                    │ best ask, settle, notify     │    trader (broadcast)
                    └──────────────────────────────┘
```

- **Threads:** one per connection, plus main and the matchmaker. At 64
  clients that's 66 threads and 4.67 GB of virtual memory (8 MB stack
  reservation each).
- **Writes:** blocking `write()` under the trader-registry lock, one
  recipient at a time, two calls per packet (header, then payload). At 64
  clients that's 131–156 syscalls per request, and 86% of the CPU is kernel
  time.
- **Coordination:** a semaphore wakes the matchmaker on every order, which
  costs a futex and a context switch per request.
- **Shutdown:** SIGHUP shuts the read side of every registered fd, waits for
  the registry to drain, and finalizes modules in order (registry, exchange,
  traders, accounts).
- **Measured weak points:**
  - One client that stops reading blocks a `write()` while the registry lock
    is held, which freezes the whole exchange.
  - Extra cores sit idle because everything serializes on that lock.
  - Hitting the fd or thread limit makes the process `exit(0)`.

  Details are in [before.md](before.md) and [stress/REPORT.md](stress/REPORT.md).

### Server 2: io_uring event loop (`uring/`)

```text
          ┌──────────────────────── one thread ────────────────────────┐
          │                                                            │
          │   ┌────────────────┐   ┌──────────────┐   ┌─────────────┐  │
          │   │ exchange_match │──►│ flush_dirty  │──►│ submit+wait │  │
          │   │ (one pass per  │   │ one SEND per │   │ one         │  │
          │   │  batch)        │   │ dirty conn   │   │ io_uring_   │  │
          │   └────────────────┘   └──────────────┘   │ enter       │  │
          │           ▲                               └──────┬──────┘  │
          │           │      for each completion (CQE):      │         │
          │   ┌───────┴──────────────────────────────────────▼──────┐  │
          │   │ ACCEPT → new CONN, arm RECV                         │  │
          │   │ RECV   → parse every whole packet → handle_packet → │  │
          │   │          replies/broadcasts appended to conn->out   │  │
          │   │ SEND   → advance; re-queue on short send            │  │
          │   │ SIGNAL → (signalfd) graceful shutdown               │  │
          │   └─────────────────────────────────────────────────────┘  │
          └──────────────────────────┬─────────────────────────────────┘
                                     │ shared memory: SQ ring / CQ ring
                                     ▼
          kernel (or, with -s, a SQPOLL kernel thread pinned to its own core)
```

Each loop iteration works like this:

1. **Run one matching pass** for everything posted in the last batch.
2. **Flush output.** Every connection with queued bytes gets one SEND.
3. **Submit and wait in one syscall.** One `io_uring_enter` submits all the
   SENDs and re-armed RECVs, then waits for completions.
4. **Handle completions.** The loop processes every completion that arrived.

At 64 clients that's 94 operations per kernel crossing and about 36 packets
per SEND.

| Design decision | Why |
|---|---|
| Notifications are appended to a per-connection `out` buffer, never written synchronously | Turns N `write()`s per broadcast into memory copies; one SEND per client per iteration carries everything |
| Two buffers per connection (`out` filled by user code, `wire` owned by the kernel until its CQE) | The kernel reads stable memory while new packets keep queuing |
| 4 MiB per-connection output cap (`-o`) | A client that stops reading is dropped; everyone else keeps trading |
| Multishot accept, re-armed after 50 ms on `EMFILE` | Out of fds means back off and keep serving, not exit |
| Signals read through a `signalfd` in the ring | Shutdown cleanup runs in normal context, with no async-signal-unsafe calls in a handler |
| Logout deferred to connection close | A trader is never freed while a broadcast is walking the registry |
| No locks | One thread owns all state; the TSan run is clean by construction |
| `-s` SQPOLL, `-C` pins the SQ thread, `-L` pins the loop | FlexSC's core specialization: submission is a memory write with no syscall |

How the FlexSC ideas map onto io_uring:

| FlexSC (OSDI 2010) | Here |
|---|---|
| Syscall pages | io_uring SQ/CQ rings |
| Syscall batching | All of an iteration's SQEs submitted by one `io_uring_enter` |
| Exception-less submission | SQPOLL: the kernel thread polls the SQ |
| Core specialization | `IORING_SETUP_SQ_AFF` pins the SQ thread to its own core |
| FlexSC-Threads (M-on-N) | One event loop for every connection |

**Unchanged on purpose:**

- The order book, the price rule and the wire protocol are all the same, and
  21/21 conformance checks pass on both servers.
- `account.c` is byte-identical.

**Two fixes ride along:**

- The order cost is computed in 64 bits, so an oversized BUY is NACKed
  instead of minting funds.
- The buyer refund reads the price before the order is freed, which removes
  the use-after-free.

### Side by side

| | Original | io_uring |
|---|---|---|
| Threads at 64 clients | 66 | 1 (2 with SQPOLL) |
| Syscalls per request, 64 clients | 131–156 | 0.02–0.03 |
| Throughput, 64 clients, 1 core | 1,477 req/s | 14,859 req/s |
| p99 latency, 64 clients | 43–161 ms | 8.9–11.3 ms |
| Kernel share of CPU | 86% | 10% |
| One client stops reading | exchange freezes | that client is dropped |
| fd limit reached | `exit(0)` | backs off, keeps serving |
| Sanitizers (ASan/UBSan/TSan) | use-after-free, signal-unsafe handler | 0 issues |

The baseline here is the original binary with `TCP_NODELAY` forced on, so
the 40 ms Nagle/delayed-ACK stall doesn't inflate the comparison. The gain is
the whole design, not io_uring alone: submission batching, output
coalescing, and no thread handoffs. An epoll + `writev` loop would capture
part of it. That comparison hasn't been run yet. See [after.md](after.md)
for the full attribution.

## Main Modules (original tree)

| Module | Responsibility | Synchronization |
|---|---|---|
| `src/main.c` | startup, accept loop, signal-triggered shutdown | module lifecycle ordering |
| `src/protocol.c` | binary packet send/receive | robust I/O for short counts |
| `src/client_registry.c` | active fd tracking and shutdown coordination | mutex plus semaphore |
| `src/server.c` | per-client packet service loop | delegates to synchronized modules |
| `src/account.c` | persistent account balances and inventory | registry mutex plus per-account mutex |
| `src/trader.c` | logged-in trader sessions, sends, broadcasts, refs | registry mutex plus recursive trader mutex |
| `src/exchange.c` | order book, matching, cancel, trade execution | exchange mutex plus matchmaker semaphore |

In `uring/`, `protocol.c`, `client_registry.c` and `server.c` are replaced by
the event loop in `uring/src/main.c`. `trader.c` and `exchange.c` keep their
APIs without locks.

## Trading Model

The server trades one item. Traders deposit funds, escrow inventory, and post limit orders.

- A buy order reserves `quantity * max_price` funds.
- A sell order reserves `quantity` inventory.
- A buy and sell match when `buy_price >= sell_price`.
- The trade quantity is the smaller remaining order quantity.
- The trade price is chosen within the overlap range, closest to the last trade price.
- Completed orders are removed; partially filled orders remain pending.
- Canceled orders release remaining reserved funds or inventory.

## Protocol

Bourse uses a binary protocol over TCP. Each packet has a fixed 12-byte
header (`include/protocol.h`) followed by an optional payload.

| Field | Size | Meaning |
|---|---:|---|
| `type` | 1 byte | packet type (followed by 1 byte of struct padding) |
| `size` | 2 bytes | payload size in network byte order |
| `timestamp_sec` | 4 bytes | seconds in network byte order |
| `timestamp_nsec` | 4 bytes | nanoseconds in network byte order |

Client-to-server packets include `LOGIN`, `STATUS`, `DEPOSIT`, `WITHDRAW`, `ESCROW`, `RELEASE`, `BUY`, `SELL`, and `CANCEL`.

Server-to-client packets include synchronous `ACK`/`NACK` responses and asynchronous `BOUGHT`, `SOLD`, `POSTED`, `CANCELED`, and `TRADED` notifications.

## Build and Run

With Docker (any OS, arm64 or amd64; builds all three trees):

```bash
docker compose build
docker compose up server                    # original server on localhost:3333
BOURSE_TREE=uring docker compose up server  # io_uring server
docker compose stop                         # sends SIGHUP: graceful shutdown
```

Natively on x86-64 Linux (the course `lib/bourse.a` and `util/client` are x86-64):

```bash
cd ORIGINAL_IMPLEMENTATION/shsagiraju-master-hw5/hw5
make            # or: make debug
./bin/bourse -p 3333
util/client -p 3333
```

The io_uring server needs Linux 5.19+ (multishot accept) and liburing:
`gcc -std=gnu11 -O2 -Iuring/include uring/src/*.c -luring -o bourse-uring`. Flags:
`-p port`, `-s` (SQPOLL), `-C cpu` (SQ thread core), `-L cpu` (loop core),
`-o bytes` (per-client output cap).

## Testing

The original implementation contains focused Criterion tests for:

- Protocol byte-level send/receive behavior and malformed packets.
- Account balance/inventory persistence and insufficient-resource checks.
- Trader login/logout, packet sending, broadcast, and login/logout stress.
- Client registry concurrent register/unregister and premature wait detection.
- Exchange posting, self-trade, no-trade, and randomized concurrent order stress.

Those tests are in `ORIGINAL_IMPLEMENTATION/shsagiraju-master-hw5/hw5/tests`.

The Docker harness adds black-box tests that run against any tree:

```bash
docker compose run --rm stress    # conformance, conservation, malformed input, overflow,
                                  # slow consumer, fd/thread exhaustion, churn, shutdown,
                                  # ASan/UBSan/TSan, throughput/latency (~20 min)
docker compose run --rm bench     # FlexSC metric grid: 1/2/4 cores × 1–64 clients (~25 min)
```

See [stress/README.md](stress/README.md) for options.

## Known Lab-Scale Limitations

This project is intentionally a concurrency and networking lab, not a production exchange.

- The order book uses linked lists, so best-price lookup and cancel are
  linear scans. At 50,000 resting orders that scan, not I/O, dominates
  latency in both servers.
- The root `src/` tree is not the fullest tested implementation and crashes
  under concurrent load; use `ORIGINAL_IMPLEMENTATION/.../hw5`.
- In the original, one slow client stalls every broadcast. The io_uring
  server fixes this with a per-client output cap.
- Neither server uses more than one core for request work. Scaling further
  means sharding I/O across rings while keeping one matching thread.
- In the io_uring server, copying each broadcast into every client's buffer
  is now the bottleneck (90% user CPU at 64 clients).
- Deposits can wrap a 32-bit balance in both servers (`account.c` is
  unchanged).
- There is no durable event log, authentication, TLS, metrics, rate limiting,
  or recovery model.
- At most 64 accounts per process lifetime (`MAX_ACCOUNTS`).
