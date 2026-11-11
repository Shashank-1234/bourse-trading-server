# Bourse stress test: review findings

Reviewed as a hiring manager would before trusting the server with traffic:
build it clean in Docker, prove the happy path, then attack correctness,
resource limits, slow clients, shutdown, memory safety and scaling.
Raw results: `stress/results/report.md` and `results.json`.
How to rerun: `stress/README.md`.

Both trees were tested:

- **original**: `ORIGINAL_IMPLEMENTATION/shsagiraju-master-hw5/hw5` (the fuller version)
- **root**: `src/` (the tree tracked in git)

Line numbers below refer to the original tree unless marked *root*.

## Verdict

The core design holds up. Every protocol check passes, and money and inventory
are conserved exactly while 32 traders cross orders concurrently. ThreadSanitizer
found **no data races or lock-order inversions**. Connection churn returns to
baseline threads and fds, and hostile input never crashes the server.

It is not production-safe. One request can mint about 4.29 billion in funds. One
idle client can freeze the whole exchange. Hitting an fd or thread limit makes
the process exit with status 0. There is a heap use-after-free on every fully
filled BUY, and each response pays a 40 ms Nagle delay at low concurrency.

The git-tracked root tree is worse: it **segfaulted in 15 of 20 runs** within
1.5 s of 16-trader load.

## Findings

| # | Severity | Finding | Tree |
|---|---|---|---|
| 1 | Critical | `quantity * price` overflows uint32, so a zero-balance trader mints funds | both |
| 2 | Critical | Root tree segfaults under load (double unref + matchmaker unlocks mid-trade) | root |
| 3 | High | Heap use-after-free in the matchmaker on every fully filled BUY | original |
| 4 | High | One client that stops reading freezes the entire exchange | both |
| 5 | High | fd or thread exhaustion makes the server `exit(0)` | both |
| 6 | High (perf) | Nagle + delayed ACK add about 40 ms to every response with a payload | both |
| 7 | Medium (perf) | Broadcast fan-out under one global lock: throughput falls as clients are added | both |
| 8 | Medium | All shutdown cleanup runs inside the SIGHUP handler | both |
| 9 | Medium (perf) | O(n) order book; every ACK rescans the whole book | both |
| 10 | Low | Deposit wrap, 64-account lifetime cap, spec conflict, `-O2 -Werror` warnings | both |

### 1. Critical: integer overflow mints money

`exchange.c:154` computes `funds_t cost = (funds_t)quantity * price` in 32 bits.

**Repro (passes every run):**
1. A new trader with balance 0 sends BUY 65536 @ 65536. The cost is 2^32, which
   wraps to 0, so the server ACKs.
2. A seller posts SELL 65536 @ 1. The trade executes at 1.
3. The matchmaker refunds the buyer `65536 × (65536 − 1)`, which is 4,294,901,760.
4. The buyer withdraws all 4,294,901,760 funds.

The same wrap happens in the matchmaker's `proceeds` and `refund` (`exchange.c:415-418`).
Deposits also wrap: 2^32−1 + 2 = 1.

**Fix:** do order arithmetic in `uint64_t` and NACK any order whose cost exceeds
`UINT32_MAX`. Check for overflow before `balance += amount` and `inventory += qty`.

### 2. Critical (root tree): segfaults under load

There are two independent bugs, both confirmed by ASan and TSan:

- **Double unref.** *root* `server.c:275` calls `trader_unref` after
  `trader_logout`, which already drops the thread's reference (`trader.h:73-77`).
  Every logout frees the trader one reference early. ASan reports use-after-free
  in `trader_unref`, `trader_logout`, `trader_send_packet` and `trader_get_account`,
  all freed at `trader.c:146`.
- **Matchmaker drops the lock mid-trade.** *root* `exchange.c:371-410` unlocks
  the exchange to send BOUGHT/SOLD/TRADED while still holding raw `ORDER*`
  pointers. It takes no trader references, then frees the orders after re-locking.
  A CANCEL in that window frees the same order first. ASan reports use-after-free
  and `attempting double-free` at `exchange.c:404-414`, freed at `exchange_cancel:270`.

**Evidence:** SIGSEGV (exit −11) in 15 of 20 runs within 1.5 s of 16 traders.
The 32-trader conservation run lost all 32 connections in about 2 s.
The ASan load run hung.

**Fix:** delete *root* `server.c:275`. Port the original tree's design: collect
trades into a pending list under the lock, take trader refs, then send after
unlocking. Better still, make the original tree the one tracked in git.

### 3. High: heap use-after-free on every fully filled BUY

`exchange.c:396-418` frees a completed buy order at line 401, then computes
`refund = qty * (max_buy->price - trade_price)` from the freed order at line 418.
ASan reports it on the first full fill in the conformance test.

It is silent in release builds only because glibc's tcache overwrites the first
16 bytes of a freed chunk, and `price` sits at offset 20. A different allocator,
or a reuse of the chunk by another thread, turns this into wrong refunds.

**Fix:** save `max_buy->price` before removing the order, or apply the account
updates before the free.

### 4. High: one slow reader freezes the exchange

`trader_broadcast_packet` (`trader.c:172-176`) holds the global trader-registry
lock while it calls `trader_send_packet`. That function holds the per-trader lock
across a blocking `write()` (`trader.c:165`, `protocol.c:108-112`).

**Repro:** a client logs in and never reads. Another client posts and cancels
orders, and each request broadcasts one notification.

| Measurement | Result (same on both trees, both reruns) |
|---|---|
| Requests before the exchange froze | 31,289 (about 2.9 s) |
| Bytes queued in the kernel toward the slow client | 870,508 |
| New LOGIN during the stall | blocked for more than 3 s (`trader_login` needs the registry lock) |
| STATUS from another trader | still served (no broadcast involved) |
| Recovery once the slow client disconnects | 4–59 ms (RST makes the blocked write fail) |
| SIGHUP during the stall | **hung; needed SIGKILL** (`shutdown(SHUT_RD)` doesn't unblock writers) |

**Fix:** never do blocking I/O while holding a shared lock. Give each client a
bounded outbound queue drained by a writer thread or non-blocking `epoll`.
Disconnect clients whose queue overflows. Snapshot the trader list under the
lock, with refs, and send outside it. As a stop-gap, set `SO_SNDTIMEO`.

### 5. High: resource exhaustion terminates the process with status 0

The csapp wrappers call `exit(0)` on any error (`csapp.c:32-43`):

- `Accept` (`main.c:87`): with `RLIMIT_NOFILE=64`, a burst of 120 connections
  logged `Accept error: Too many open files`, then the server exited with 0 and
  dropped every client.
- `Pthread_create` (`main.c:92`): under a 512 MB address-space cap, about 16–24
  threads in (each reserves an 8 MB stack plus a malloc arena), the server logged
  `Pthread_create error: Resource temporarily unavailable` and exited with 0.

Exit status 0 means supervisors (`systemd Restart=on-failure`, Kubernetes
`OnFailure`) treat the crash as a clean stop and don't restart.

**Fix:** handle `EMFILE`/`ENFILE` by backing off and keeping a spare fd to accept
and close. Cap concurrent connections, or use a thread pool or event loop.
Reject cleanly when full. Exit non-zero on fatal errors.

### 6. High (perf): about 40 ms per response from Nagle and delayed ACK

`proto_send_packet` writes the 12-byte header and the payload as two `write()`
calls (`protocol.c:108-112`), and accepted sockets keep Nagle enabled. The payload
waits for the client's delayed ACK.

I proved this without editing source: the same binary was run with and without
an `LD_PRELOAD` shim that only sets `TCP_NODELAY` on accepted sockets
(`stress/nodelay_shim.c`).

| Clients | As built | With `TCP_NODELAY` |
|---:|---:|---:|
| 1 | 26 req/s, p50 44.6 ms | 16,102 req/s, p50 55 µs (about 620×) |
| 4 | 101 req/s, p50 44.0 ms | 7,364 req/s, p50 467 µs (73×) |

At 16+ clients the as-built server looks better (5,019 req/s, p50 1.7 ms), because
constant broadcast traffic keeps ACKs flowing. That masks the bug under load and
exposes it at low traffic.

**Fix:** set `TCP_NODELAY` on accept and send header and payload together with
`writev()`, which also halves syscalls.

### 7. Medium (perf): broadcast fan-out caps the whole exchange

Every POSTED, CANCELED and TRADED notification goes to every logged-in trader,
one after another, under the global registry lock. Per-request work is O(N).
With `TCP_NODELAY` (median of 3 runs):

| Clients | Req/s | Notifications per request | Notifications/s | p99 |
|---:|---:|---:|---:|---:|
| 1 | 16,102 | 1.8 | about 29 K | 0.16 ms |
| 4 | 7,364 | 6.9 | about 51 K | 1.3 ms |
| 16 | 4,471 | 24.7 | about 110 K | 6.8 ms |
| 64 | 1,099 | 98 | about 108 K | 315 ms (max 1.2 s) |

Delivery levels off at about 110 K notifications/s, which is about 220 K
`write()` syscalls/s through one lock. Adding clients past that point only adds
latency.

**Fix:** encode each broadcast once into a shared refcounted buffer and enqueue
it per client outside the global lock (see finding 4). Writer threads or an
event loop then batch many notifications into one `writev`.

### 8. Medium: shutdown runs all cleanup inside the signal handler

`sighup_handler` (`main.c:17-21`) calls `terminate()`. That function takes
mutexes, waits on semaphores, joins the matchmaker and frees memory, none of
which is async-signal-safe. TSan flagged 89 signal-unsafe calls.

Shutdown was clean in 20 of 20 loaded runs here, but only because Linux happened
to deliver SIGHUP to the main thread while it sat in `accept()`. If a service
thread receives it, `creg_wait_for_empty` waits for that same thread to
unregister, and it never can. The process deadlocks.

SIGTERM is not handled either, so a plain `docker stop` kills the server without
cleanup. `docker-compose.yml` sets `stop_signal: SIGHUP` to work around this.

**Fix:** block SIGHUP/SIGTERM in all threads and handle them in a dedicated
`sigwait()` thread, or use a self-pipe or flag that makes the accept loop exit.
Then run `terminate()` from normal context.

### 9. Medium (perf): linear order book

`exchange_get_status` scans both lists on every ACK, because `fill_status_info`
runs for every request. The matchmaker rescans both lists for each trade, and
cancel is a linear search. With 4 clients and `TCP_NODELAY`:

| Resting orders | STATUS p50 | BUY+CANCEL p50 | Time to build the book |
|---:|---:|---:|---:|
| 0 | 143 µs | 248 µs | – |
| 1,000 | 160 µs | 549 µs | 0.04 s |
| 10,000 | 180 µs | 647 µs | 0.98 s |
| 50,000 | 606 µs | 893 µs | 8.1 s |

The throughput figures at these depths were noisy (see caveats), so I only claim
the p50 trend. Building the book is O(n²), because each post rescans it.

**Fix:** keep the best bid and ask in a price-level structure (sorted map or
heap of FIFO queues) and index orders by id for O(1) cancel. Cache bid, ask and
last instead of recomputing them for every ACK.

### 10. Low

- **Deposit/escrow overflow:** balances and inventory wrap silently (see finding 1).
- **Account capacity:** `MAX_ACCOUNTS=64` and accounts are never evicted, so the
  process can serve only 64 distinct users in its lifetime. Past that, logins
  NACK cleanly. `MAX_TRADERS` is declared but not enforced.
- **Spec conflict:** README-2.md says a second login with the same name must fail;
  `include/trader.h` says it is allowed. The implementation allows it. Pick one
  and document it.
- **Build hygiene:** at `-O2`, gcc 13 warns `'rm' may be used uninitialized`
  (`exchange.c:400,406`). The project Makefile builds with `-Werror`, so an
  optimized build would fail.

## What held up

- **Protocol conformance, 21 of 21:** NACKs for every invalid request, correct
  trade price inside the overlap, correct buyer refund, partial fill followed by
  cancel, and BOUGHT/SOLD/TRADED/POSTED delivery.
- **Conservation under load:** 32 traders, 36,632 TRADED notifications. All
  3,200,000,000 funds and 32,000,000 inventory units were accounted for after
  settlement, with an empty book.
- **Hostile input:** 11 of 11 cases survived, including random bytes, truncated
  frames, a payload size that lies, a 64 KB login name, embedded NUL bytes,
  zero quantity or price, and 10,000 random well-framed packets. A healthy client
  was served after each case, and ASan found nothing in the input handling.
- **Lifecycle:** 3,200 connect/login/trade/disconnect cycles returned to
  baseline (threads 2→2, fds 4→4). Under LeakSanitizer, no leaks were reported.
- **Locking:** TSan found no data races and no lock-order inversions.

## Method and caveats

- Docker on Colima, 8 vCPU arm64 VM. Everything is built from source; the x86-64
  `lib/bourse.a` is not needed. The load generator runs in the same VM as the
  server, so absolute numbers include its CPU cost.
- The Mac host was heavily loaded during the runs (load average about 90–125).
  Performance points are the median of 3 trials. Treat absolute numbers as
  indicative and ratios as the reliable part. The individual trials are in
  `results.json`.
- Thread exhaustion was triggered with `RLIMIT_AS`, as a stand-in for a container
  memory limit. fd exhaustion used `RLIMIT_NOFILE=64`.
- The `TCP_NODELAY` shim is an experiment tool. It does not fix anything in the
  shipped binary.
- The provided Criterion unit tests were not run; they target the instructor's
  library layout.
