# Before: original Bourse server, all metrics

This is the baseline for the io_uring work in [after.md](after.md). The server
is the `original` tree (`ORIGINAL_IMPLEMENTATION/shsagiraju-master-hw5/hw5`):
one POSIX thread per connection, blocking `read()`/`write()`, a matchmaker
thread woken by a semaphore, and mutexes around every shared module.
Architecture and build: [README.md](README.md). Code-review findings with file:line
and fixes: [stress/REPORT.md](stress/REPORT.md).

**Two baseline configurations** appear in every performance table:

- **sync**: the binary as built.
- **sync+nodelay**: the same binary with `TCP_NODELAY` forced on accepted
  sockets through an `LD_PRELOAD` shim. As built, every response waits about
  40 ms for Nagle plus delayed ACK. This configuration removes that one
  artifact, so it is the fair baseline for judging the syscall architecture.
  after.md compares against it.

## Scorecard

| Area | Metric | Result |
|---|---|---|
| Correctness | Protocol conformance | 21/21 checks pass |
| Correctness | Money/inventory conservation, 32 concurrent traders | Exact (3.2 B funds, 32 M units) |
| Safety | Order-cost overflow | **Mints 4,294,901,760 funds from a zero balance** |
| Safety | Memory errors (ASan/TSan) | Heap use-after-free on every fully filled BUY (`exchange.c:418`) |
| Safety | Signal handling (TSan) | 89 async-signal-unsafe calls in the SIGHUP handler |
| Robustness | One client stops reading | **Whole exchange freezes** after 31,289 requests; shutdown hangs |
| Robustness | fd limit reached | Process `exit(0)` |
| Robustness | Thread/memory limit reached | Process `exit(0)` at about 16–24 threads (512 MB address-space cap) |
| Robustness | 3,200 connect/trade/disconnect cycles | No thread or fd leak |
| Scale | Peak throughput (as built) | 7,432 req/s (1 core, 16 clients) |
| Scale | Throughput at 64 clients, best of 1/2/4 cores | 4,365 req/s as built; 1,922 req/s with NODELAY |
| Scale | Extra cores | **Not used.** 63–67% idle on 4 cores at 64 clients |
| Latency | 1 client, mean | 38.8 ms as built; 50 µs with NODELAY |
| Latency | 64 clients, p99 | 39–108 ms as built; 43–161 ms with NODELAY |
| Kernel overhead | Syscalls per request, 64 clients | 131–176 |
| Kernel overhead | Kernel share of CPU, 1 core, NODELAY, 64 clients | 86% |
| Footprint | Threads at 64 clients | 66 (one per client + main + matchmaker) |
| Footprint | Virtual memory at 64 clients | 4.67 GB (an 8 MB stack reservation per thread) |

## 1. Environment and method

- **Machine:** Docker on Colima, 8 vCPU arm64 VM, Linux 6.8, on an Apple
  Silicon Mac. The host was busy during the runs (load average 90–125), so
  every performance point is the **median of 3 trials**. The trial spread is
  in `stress/results/flexsc/results.json` and is mostly within about 3%.
- **Pinning:** server on cores `0..k-1` for k = 1, 2, 4; load generator on
  cores 4–7. The VM's vCPUs are host threads, so pinning inside the guest
  does not pin physical cores.
- **Workload:** `stress/loadgen.c`, closed loop. Each client sends one
  request, waits for the ACK, and repeats. The mix is random BUY/SELL around
  price 1000 ± 20 (crossing orders trade) plus 20% CANCEL. Every POSTED,
  CANCELED and TRADED notification is broadcast to every logged-in trader, so
  per-request work grows with the client count.
- **Window:** 6 s per point. Server counters (`perf stat` software events and
  syscall tracepoints, plus `/proc/<pid>/stat` CPU times) are sampled over
  exactly the load generator's measured window.
- **Client cap: 64.** Each client needs its own account, and `MAX_ACCOUNTS=64`
  per process lifetime.
- **Hardware counters: not available.** The VM exposes no PMU, so IPC and
  cache/TLB MPKI (FlexSC Tables 4/5) are `n/a` here (see section 6).

## 2. Correctness, safety and robustness

| Scenario | Verdict | Severity | Result |
|---|---|---|---|
| protocol_conformance | PASS |  | 21/21 protocol and accounting checks passed |
| conservation_under_load | PASS |  | 32 traders, 12,706 requests (NODELAY shim), 36,632 TRADED notifications: every unit of money (3,200,000,000) and inventory (32,000,000) accounted for after settlement |
| malformed_input | PASS |  | server stayed up and served a healthy client after 11/11 hostile inputs |
| arithmetic_overflow | FAIL | critical | a trader with balance 0 posted BUY 65536 @ 65536 (cost 2^32 wraps to 0), traded against a 1-unit ask, and withdrew 4,294,901,760 funds that never existed; deposits also wrap (2^32-1 + 2 = 1) |
| slow_consumer | FAIL | high | one client that stops reading froze the exchange after 31,289 requests (2.86s): new logins blocked >3s, all broadcasts blocked; SIGHUP shutdown hung until SIGKILL |
| fd_exhaustion | FAIL | high | with RLIMIT_NOFILE=64, the 120-connection burst made accept() fail and the server exited with code 0 (all clients dropped; a supervisor sees 'success') |
| thread_exhaustion | FAIL | high | thread-per-connection: at ~16 threads pthread_create failed and the server exited with code 0 instead of refusing the connection |
| connection_churn | PASS |  | 3,200 connect/login/trade/disconnect cycles at 152/s; threads 2->2, fds 4->4, RSS 1624->2192 KB |
| account_capacity | PASS |  | 64/70 distinct user names could log in; logins past 64 are NACKed and existing users still work. Accounts are never evicted, so this is a lifetime limit of 64 users per process |
| duplicate_login | INFO |  | same user on two connections: first ACK, second ACK. README-2.md says the second login should fail; include/trader.h says it is allowed. The spec conflicts, so this is a design call |
| shutdown_under_load | PASS |  | SIGHUP after 1.5s of 16-trader load: 10/10 clean exits (slowest 0.004s), 0 hung, 0 crashed during shutdown |
| sanitizer_asan | FAIL | high | ASan+UBSan+LSan: 1 distinct issue(s): ASan heap-use-after-free at matchmaker exchange.c:418 |
| sanitizer_tsan | FAIL | high | TSan: 2 distinct issue(s): TSan heap-use-after-free at matchmaker exchange.c:418; TSan signal-unsafe call inside of a signal at sighup_handler main.c:20 -> terminate() |

Sanitizer details for the original tree:

- **ASan heap-use-after-free at `matchmaker exchange.c:418`**, freed at
  `exchange.c:401`. The buyer refund reads `max_buy->price` after the order
  was freed. It fires on the first full fill in the conformance test.
- **TSan:** the same use-after-free, plus **89 signal-unsafe calls**
  (`free`, `pthread_join`, mutexes) from `sighup_handler → terminate()`.
- **TSan data races: none. Lock-order inversions: none.** The locking
  discipline is sound. The defects are object lifetime, arithmetic, and
  blocking I/O under locks.

Slow-consumer detail (both reruns identical): 31,289 requests until the
freeze, with 870,508 bytes queued toward the idle client. New LOGIN requests
blocked for more than 3 s. STATUS from other traders was still served. Once
the slow client disconnected, service recovered in 4–59 ms. SIGHUP during the
freeze hung until SIGKILL.

## 3. Infrastructure footprint

| Metric | Value |
|---|---|
| Docker image (all trees, sanitizer builds, perf, liburing) | 758 MB |
| Release binary | 178 KB |
| Threads: idle / 64 clients | 2 / 66 |
| Virtual memory: idle / 64 clients | 10.5 MB / 4.67 GB |
| Resident memory: idle / 64 clients | 1.6 MB / 2.6 MB |
| File descriptors at 64 clients | 68 |
| Connection churn | 152 cycles/s (connect, login, deposit, buy, cancel, close); threads 2→2, fds 4→4 |
| Shutdown signal | SIGHUP only. SIGTERM is not handled, so `docker stop` kills it without cleanup. |
| Exit status on fatal resource errors | 0 (supervisors won't restart it) |
| Graceful shutdown under 16-trader load | 10/10 clean, slowest 0.004 s |

## 4. Concurrency model

| Property | Value | Consequence |
|---|---|---|
| Threads | 1 per connection + main + matchmaker | Memory reservation and scheduler load grow with clients |
| Broadcast | Registry lock held while `write()`ing to every trader in turn | O(N) blocking syscalls per notification under one global lock; one slow reader stalls everyone |
| Writes per packet | 2 (`write` header, `write` payload) | Nagle stalls; twice the syscalls |
| Matchmaker wakeup | Semaphore V per order; drained before each pass | Handoff on every order: futex + context switch |
| futex calls per request, 64 clients | 1.3–5.4 (more cores, more contention) | Lock handoffs grow with cores |
| Context switches per request | 1.1–4.0 | Each request crosses threads at least twice |

## 5. Scale and performance (FlexSC metric set)

All tables use the original binary. Rows are core counts; columns are
concurrent clients.

#### Throughput (req/s)

| Config | Cores | 1 client | 4 clients | 16 clients | 64 clients |
|---|---:|---:|---:|---:|---:|
| sync | 1 | 26 | 101 | 7,432 | 3,678 |
| sync | 2 | 26 | 100 | 5,774 | 4,365 |
| sync | 4 | 26 | 103 | 5,402 | 4,264 |
| sync+nodelay | 1 | 19,821 | 9,334 | 4,226 | 1,477 |
| sync+nodelay | 2 | 16,388 | 9,456 | 4,800 | 1,922 |
| sync+nodelay | 4 | 16,318 | 8,075 | 4,985 | 1,898 |

#### Mean latency (µs)

| Config | Cores | 1 client | 4 clients | 16 clients | 64 clients |
|---|---:|---:|---:|---:|---:|
| sync | 1 | 38,802 | 39,680 | 2,153 | 17,509 |
| sync | 2 | 38,962 | 40,242 | 2,780 | 14,721 |
| sync | 4 | 38,972 | 39,022 | 2,973 | 15,057 |
| sync+nodelay | 1 | 50.2 | 428.1 | 3,787 | 43,470 |
| sync+nodelay | 2 | 60.7 | 422.6 | 3,334 | 33,400 |
| sync+nodelay | 4 | 60.9 | 494.9 | 3,210 | 33,835 |

#### p99 latency (µs)

| Config | Cores | 1 client | 4 clients | 16 clients | 64 clients |
|---|---:|---:|---:|---:|---:|
| sync | 1 | 46,662 | 46,662 | 8,651 | 108,003 |
| sync | 2 | 48,759 | 51,380 | 41,943 | 39,322 |
| sync | 4 | 46,662 | 50,856 | 41,943 | 42,467 |
| sync+nodelay | 1 | 109.6 | 3,965 | 12,321 | 161,481 |
| sync+nodelay | 2 | 139.3 | 1,147 | 7,209 | 67,109 |
| sync+nodelay | 4 | 143.4 | 1,196 | 7,340 | 42,992 |

#### Notifications delivered per second

| Config | Cores | 1 client | 4 clients | 16 clients | 64 clients |
|---|---:|---:|---:|---:|---:|
| sync | 1 | 71 | 766 | 191,104 | 371,420 |
| sync | 2 | 71 | 758 | 148,405 | 440,435 |
| sync | 4 | 71 | 776 | 138,569 | 430,622 |
| sync+nodelay | 1 | 35,506 | 65,112 | 108,527 | 151,005 |
| sync+nodelay | 2 | 29,732 | 66,798 | 116,692 | 183,392 |
| sync+nodelay | 4 | 29,680 | 57,433 | 121,522 | 192,658 |

#### Syscalls per request

| Config | Cores | 1 client | 4 clients | 16 clients | 64 clients |
|---|---:|---:|---:|---:|---:|
| sync | 1 | 10.64 | 19.12 | 46.88 | 164.62 |
| sync | 2 | 10.94 | 20.55 | 52.69 | 173.20 |
| sync | 4 | 11.02 | 20.39 | 53.32 | 175.95 |
| sync+nodelay | 1 | 8.42 | 15.94 | 43.65 | 156.12 |
| sync+nodelay | 2 | 10.20 | 22.61 | 41.30 | 130.86 |
| sync+nodelay | 4 | 10.20 | 22.94 | 41.60 | 132.76 |

#### Context switches per request

| Config | Cores | 1 client | 4 clients | 16 clients | 64 clients |
|---|---:|---:|---:|---:|---:|
| sync | 1 | 1.794 | 1.832 | 1.867 | 1.766 |
| sync | 2 | 1.865 | 2.142 | 3.604 | 3.666 |
| sync | 4 | 1.910 | 2.108 | 3.490 | 3.579 |
| sync+nodelay | 1 | 1.900 | 1.080 | 1.309 | 1.931 |
| sync+nodelay | 2 | 2.590 | 4.047 | 2.842 | 2.047 |
| sync+nodelay | 4 | 2.612 | 4.017 | 3.020 | 2.042 |

#### Server CPU per request (µs, user+kernel, all threads)

| Config | Cores | 1 client | 4 clients | 16 clients | 64 clients |
|---|---:|---:|---:|---:|---:|
| sync | 1 | 64.1 | 82.5 | 133.6 | 271.4 |
| sync | 2 | 192.3 | 150.0 | 131.3 | 311.2 |
| sync | 4 | 192.3 | 145.6 | 156.4 | 350.2 |
| sync+nodelay | 1 | 34.8 | 106.9 | 236.2 | 675.8 |
| sync+nodelay | 2 | 53.3 | 149.6 | 299.0 | 653.7 |
| sync+nodelay | 4 | 52.9 | 192.7 | 320.9 | 686.6 |

#### Execution-time breakdown at 64 clients (share of the pinned cores)

| Config | Cores | User | Kernel | Idle | write/req | read/req | futex/req | io_uring_enter/req | SQEs per enter |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| sync | 1 | 62% | 38% | 0% | 161.32 | 1.97 | 1.31 | 0.000 | n/a |
| sync | 2 | 42% | 26% | 32% | 166.52 | 1.95 | 4.70 | 0.000 | n/a |
| sync | 4 | 22% | 16% | 63% | 168.58 | 1.97 | 5.37 | 0.000 | n/a |
| sync+nodelay | 1 | 13% | 86% | 0% | 152.77 | 1.97 | 1.38 | 0.000 | n/a |
| sync+nodelay | 2 | 14% | 49% | 37% | 126.76 | 1.98 | 2.11 | 0.000 | n/a |
| sync+nodelay | 4 | 8% | 25% | 67% | 128.68 | 1.97 | 2.11 | 0.000 | n/a |

#### Order-book depth (original, 4 clients, TCP_NODELAY shim)

| Resting orders | STATUS p50 µs | STATUS p99 µs | BUY+CANCEL p50 µs | BUY+CANCEL p99 µs | Build book s |
|---:|---:|---:|---:|---:|---:|
| 0 | 143.4 | 1,704 | 247.8 | 925.7 | 0.00 |
| 1,000 | 159.7 | 639.0 | 548.9 | 14,680 | 0.04 |
| 10,000 | 180.2 | 2,752 | 647.2 | 5,308 | 0.98 |
| 50,000 | 606.2 | 4,981 | 892.9 | 1,704 | 8.07 |

How to read these:

- **As built, 1–4 clients run at about 100 req/s with a 39 ms mean.** That's
  the Nagle floor. At 16+ clients, the as-built binary looks better than
  NODELAY, because constant broadcast traffic keeps ACKs flowing and Nagle
  coalesces the many small broadcast writes.
- **Throughput falls as clients are added.** Each request triggers about one
  notification per client, written one syscall at a time under the global
  lock: 1.8 notifications per request at 1 client, 98 at 64.
- **More cores don't help.** At 64 clients, 4 cores sit 63–67% idle, because
  all the work serializes on the trader-registry lock.
- **Kernel time dominates with NODELAY:** 86% of the single core at 64
  clients, with 153 `write()` calls per request. Reducing exactly this kind
  of overhead is FlexSC's goal.
- **Order-book depth:** latency grows with resting orders, because every ACK
  rescans the whole linked-list book. Throughput at depth was noisy, so only
  the latency trend is claimed.

## 6. Hardware counters (FlexSC Tables 1, 4, 5)

FlexSC's micro-architectural tables report user- and kernel-mode IPC and
misses per kilo-instruction for L1d, L1i, L2/L3, d-TLB, i-TLB and branches.
This VM reports every hardware event as `<not supported>`. The benchmark
already requests them (`cycles`, `instructions`, `L1-dcache-load-misses`,
`L1-icache-load-misses`, `LLC-load-misses`, `dTLB-load-misses`,
`iTLB-load-misses`, `branch-misses`, each with `:u` and `:k`). On bare-metal
Linux or a cloud VM with a vPMU, the same command fills in the IPC/MPKI table:

```bash
TRIALS=3 docker compose run --rm bench    # writes stress/results/flexsc/report.md
```

## 7. Reproduce

```bash
docker compose run --rm stress                                     # section 2 (+ sanitizers)
TRIALS=3 DURATION=6 docker compose run --rm -e TRIALS -e DURATION bench   # sections 4–5
python3 stress/make_tables.py before                               # regenerates these tables
```
