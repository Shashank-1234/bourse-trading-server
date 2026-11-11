#!/usr/bin/env bash
# Entry point for `docker compose run --rm stress`.
#   TREES="original root"   source trees to test
#   PERF_TREES="original"   trees to benchmark
#   DURATION=10             seconds per performance point
#   ONLY=sc_overflow,...    run only these scenarios (skips sanitizers and perf)
#   SKIP_PERF=1             skip the performance sweep
set -euo pipefail
exec python3 -u /stress/suite.py "$@"
