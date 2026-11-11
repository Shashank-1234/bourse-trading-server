# Bourse trading server: build + stress-test image.
#
#   docker compose up server          # run the server on localhost:3333
#   docker compose run --rm stress    # run the full stress suite
#
# Builds natively for the host architecture (arm64 or amd64).
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential gdb valgrind python3 procps iproute2 util-linux \
        liburing-dev linux-tools-generic \
    && rm -rf /var/lib/apt/lists/* \
    && ln -sf "$(ls /usr/lib/linux-tools/*/perf | head -1)" /usr/local/bin/perf

# Three source trees: the git-tracked root tree, the fuller original one, and
# the io_uring rewrite (uring/).
COPY src/      /src/root/src/
COPY include/  /src/root/include/
COPY ORIGINAL_IMPLEMENTATION/shsagiraju-master-hw5/hw5/src/      /src/original/src/
COPY ORIGINAL_IMPLEMENTATION/shsagiraju-master-hw5/hw5/include/  /src/original/include/
COPY uring/src/      /src/uring/src/
COPY uring/include/  /src/uring/include/
COPY stress/   /stress/
COPY docker/build.sh /usr/local/bin/build-bourse

RUN chmod +x /usr/local/bin/build-bourse /stress/run_all.sh && build-bourse

# Default: run the original (fuller) tree's release build on port 3333.
ENV BOURSE_TREE=original
EXPOSE 3333
CMD ["sh", "-c", "exec /opt/bourse/${BOURSE_TREE}/release/bourse -p 3333"]
