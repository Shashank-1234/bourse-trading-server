#!/usr/bin/env bash
# Builds every server variant the stress suite needs.
#
#   /opt/bourse/<tree>/<variant>/bourse
#     tree:    root      -> ./src + ./include (the tree tracked in git)
#              original  -> ORIGINAL_IMPLEMENTATION/.../hw5 (the fuller version)
#     variant: release   -> -O2, what you would actually run
#              asan      -> AddressSanitizer + UndefinedBehaviorSanitizer
#              tsan      -> ThreadSanitizer
#
# The server is built from source only. lib/bourse.a is an x86-64 instructor
# archive; every symbol the server needs is defined in src/, so it isn't linked.
set -euo pipefail

COMMON="-std=gnu11 -fcommon -g -Wall -pthread"
declare -A FLAGS=(
  [release]="-O2"
  # recover: keep running after the first report so one run lists every bug
  [asan]="-O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fsanitize-recover=address"
  [tsan]="-O1 -fno-omit-frame-pointer -fsanitize=thread"
)

for tree in root original uring; do
  extra=""
  [ "$tree" = uring ] && extra="-luring"     # io_uring event-loop server (uring/)
  for variant in release asan tsan; do
    out=/opt/bourse/$tree/$variant
    mkdir -p "$out"
    # shellcheck disable=SC2086
    gcc $COMMON ${FLAGS[$variant]} -I "/src/$tree/include" /src/$tree/src/*.c $extra \
        -o "$out/bourse" 2> "$out/build.log" || { cat "$out/build.log"; exit 1; }
    echo "built $tree/$variant ($(grep -c warning "$out/build.log" || true) warnings)"
  done
done

# Load generator, compiled against the project's own protocol.h so the
# wire layout (including struct padding) is exactly what the server expects.
gcc -std=gnu11 -O2 -g -Wall -pthread -I /src/root/include \
    /stress/loadgen.c -o /opt/bourse/loadgen -lm
echo "built loadgen"

gcc -O2 -Wall -shared -fPIC /stress/nodelay_shim.c -o /opt/bourse/nodelay.so -ldl
echo "built nodelay.so (experiment shim)"

gcc -std=gnu11 -O2 -g -Wall -pthread /stress/syscall_bench.c -o /opt/bourse/syscall_bench -luring
echo "built syscall_bench"
