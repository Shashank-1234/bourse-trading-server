# Docker setup and stress suite

## Run the server

```bash
docker compose up server                    # original (fuller) tree on localhost:3333
BOURSE_TREE=root docker compose up server   # the git-tracked root tree instead
```

`docker compose stop` sends SIGHUP, which is the server's graceful-shutdown
signal. The server does not handle SIGTERM, so a plain `docker stop` on an
unconfigured container would kill it without cleanup.

The image builds natively (arm64 or amd64). It does not link the x86-64
instructor archive `lib/bourse.a`, since `src/` defines every symbol the
server needs. `util/client` is an x86-64 binary and is not copied into the
image; use `stress/suite.py`'s `Client` class or `loadgen` instead.

Metrics:
[../before.md](../before.md) (original server) and [../after.md](../after.md)
(io_uring server, `BOURSE_TREE=uring`).

## FlexSC-style benchmark

```bash
TRIALS=3 DURATION=6 docker compose run --rm -e TRIALS -e DURATION bench   # ~25 min
python3 stress/make_tables.py before   # or: after
```

`flexsc_bench.py` runs 4 server configs x 1/2/4 cores x 1-64 clients plus
`syscall_bench` (cost vs. batch size). Results land in `stress/results/flexsc/`.

## Run the stress suite

```bash
docker compose run --rm stress                       # everything, ~20 min
SKIP_PERF=1 docker compose run --rm -e SKIP_PERF stress
ONLY=sc_overflow,sc_slow_consumer docker compose run --rm -e ONLY stress
TREES=original DURATION=5 docker compose run --rm -e TREES -e DURATION stress
```

Results land in `stress/results/`: `report.md`, `results.json`, and per-run
server logs and sanitizer reports under `<tree>/logs/`.

## What is built

| Path in image | What |
|---|---|
| `/opt/bourse/{root,original}/release/bourse` | `-O2` build |
| `/opt/bourse/{root,original}/asan/bourse` | AddressSanitizer + UBSan (+ LeakSanitizer) |
| `/opt/bourse/{root,original}/tsan/bourse` | ThreadSanitizer (run under `setarch -R`) |
| `/opt/bourse/loadgen` | C closed-loop load generator (`stress/loadgen.c`) |
| `/opt/bourse/nodelay.so` | experiment-only `LD_PRELOAD` shim that sets `TCP_NODELAY` on accepted sockets |

## Scenarios

| Scenario | Question it answers |
|---|---|
| `protocol_conformance` | Does every request type, NACK path, trade price, refund and notification behave as specified? |
| `conservation_under_load` | With 32 traders crossing orders concurrently, is every unit of money and inventory accounted for after settlement? |
| `malformed_input` | Do garbage bytes, truncated frames, 64 KB names and random packets crash the server or hurt other clients? |
| `arithmetic_overflow` | Can `quantity * price` or deposits wrap a 32-bit value? |
| `slow_consumer` | What happens to everyone else when one client stops reading its socket? |
| `fd_exhaustion` / `thread_exhaustion` | Does the server refuse work gracefully at resource limits, or exit? |
| `connection_churn` | Do threads, fds and memory return to baseline after thousands of connect/trade/disconnect cycles? |
| `account_capacity` / `duplicate_login` | Where are the hard limits and spec ambiguities? |
| `shutdown_under_load` | Does SIGHUP shut down cleanly while traders are active? |
| `sanitizer_asan` / `sanitizer_tsan` | Memory errors, undefined behavior, leaks and data races under real traffic |
| perf | Throughput and latency vs. client count (with and without `TCP_NODELAY`) and vs. order-book depth |

`loadgen` can also be pointed at any running server:

```bash
docker compose run --rm --entrypoint bash stress -c \
  '/opt/bourse/original/release/bourse -p 3333 & sleep .3; /opt/bourse/loadgen -p 3333 -c 16 -d 10'
```
