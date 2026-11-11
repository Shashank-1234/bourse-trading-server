/*
 * syscall_bench: FlexSC Figures 9/10 analog.
 *
 * Cost per call (ns) of a synchronous syscall vs. io_uring submissions in
 * batches of N, on the same core ("batched") and with an SQPOLL kernel
 * thread pinned to another core ("sqpoll", FlexSC's core specialization).
 *
 *   null  getppid() vs IORING_OP_NOP          (pure crossing/dispatch cost)
 *   send  write() of a 40-byte Bourse ACK vs IORING_OP_SEND over loopback TCP
 *         (the server's dominant syscall; a pinned thread drains the peer)
 *
 * Usage: syscall_bench [-c user_cpu] [-k sq_cpu] [-r recv_cpu] [-n iters]
 * Output: one JSON object per line.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <getopt.h>
#include <liburing.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int user_cpu = 0, sq_cpu = 1, recv_cpu = 2;
static long iters = 200000;

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void pin(int cpu) {
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof s, &s);
}
static inline void relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__)
    __builtin_ia32_pause();
#endif
}

static int ring_init(struct io_uring *r, int sqpoll) {
    struct io_uring_params p;
    memset(&p, 0, sizeof p);
    if (sqpoll) {
        p.flags = IORING_SETUP_SQPOLL | IORING_SETUP_SQ_AFF;
        p.sq_thread_cpu = (unsigned)sq_cpu;
        p.sq_thread_idle = 1000;
    } else {
        p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
    }
    int rc = io_uring_queue_init_params(512, r, &p);
    if (rc == -EINVAL && !sqpoll) rc = io_uring_queue_init(512, r, 0);
    return rc;
}

/* Submit `batch` prepared SQEs and reap `batch` CQEs. */
static void reap(struct io_uring *r, int batch, int sqpoll) {
    if (sqpoll) {
        io_uring_submit(r);                          /* no syscall while the SQ thread is awake */
        while (io_uring_cq_ready(r) < (unsigned)batch) relax();
    } else {
        io_uring_submit_and_wait(r, (unsigned)batch);
        while (io_uring_cq_ready(r) < (unsigned)batch) {
            struct io_uring_cqe *c;
            io_uring_wait_cqe(r, &c);
        }
    }
    io_uring_cq_advance(r, (unsigned)batch);
}

/* ---------------- null call ---------------- */
static double sync_null(void) {
    uint64_t t0 = now_ns();
    for (long i = 0; i < iters; i++) syscall(SYS_getppid);   /* bypass any libc caching */
    return (double)(now_ns() - t0) / iters;
}
static double uring_null(int batch, int sqpoll) {
    struct io_uring r;
    if (ring_init(&r, sqpoll) < 0) return -1;
    long rounds = iters / batch;
    uint64_t t0 = now_ns();
    for (long k = 0; k < rounds; k++) {
        for (int i = 0; i < batch; i++) io_uring_prep_nop(io_uring_get_sqe(&r));
        reap(&r, batch, sqpoll);
    }
    double ns = (double)(now_ns() - t0) / (rounds * batch);
    io_uring_queue_exit(&r);
    return ns;
}

/* ---------------- 40-byte send ---------------- */
static int tx_fd, rx_fd;
static atomic_long rx_total;
static atomic_int rx_stop;

static void *drain(void *arg) {
    (void)arg;
    pin(recv_cpu);
    char buf[1 << 16];
    while (!atomic_load(&rx_stop)) {
        ssize_t n = read(rx_fd, buf, sizeof buf);
        if (n <= 0) break;
        atomic_fetch_add(&rx_total, n);
    }
    return NULL;
}
static void tcp_pair(void) {
    int l = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    bind(l, (struct sockaddr *)&a, sizeof a);
    listen(l, 1);
    getsockname(l, (struct sockaddr *)&a, &al);
    tx_fd = socket(AF_INET, SOCK_STREAM, 0);
    connect(tx_fd, (struct sockaddr *)&a, sizeof a);
    rx_fd = accept(l, NULL, NULL);
    setsockopt(tx_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    close(l);
}
static void wait_drained(long expect) {
    while (atomic_load(&rx_total) < expect) relax();
}
static double sync_send(void) {
    char msg[40] = { 10 };
    long base = atomic_load(&rx_total);
    uint64_t t0 = now_ns();
    for (long i = 0; i < iters; i++)
        if (write(tx_fd, msg, sizeof msg) != sizeof msg) return -1;
    wait_drained(base + iters * 40);
    return (double)(now_ns() - t0) / iters;
}
static double uring_send(int batch, int sqpoll) {
    struct io_uring r;
    if (ring_init(&r, sqpoll) < 0) return -1;
    static char msgs[128][40];
    long rounds = iters / batch, base = atomic_load(&rx_total);
    uint64_t t0 = now_ns();
    for (long k = 0; k < rounds; k++) {
        for (int i = 0; i < batch; i++) {
            struct io_uring_sqe *s = io_uring_get_sqe(&r);
            io_uring_prep_send(s, tx_fd, msgs[i], 40, MSG_NOSIGNAL);
        }
        reap(&r, batch, sqpoll);
    }
    wait_drained(base + rounds * batch * 40);
    double ns = (double)(now_ns() - t0) / (rounds * batch);
    io_uring_queue_exit(&r);
    return ns;
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "c:k:r:n:")) != -1) {
        if (opt == 'c') user_cpu = atoi(optarg);
        else if (opt == 'k') sq_cpu = atoi(optarg);
        else if (opt == 'r') recv_cpu = atoi(optarg);
        else if (opt == 'n') iters = atol(optarg);
    }
    pin(user_cpu);
    static const int batches[] = { 1, 2, 4, 8, 16, 32, 64, 128 };
    const int nb = sizeof batches / sizeof batches[0];

    printf("{\"call\":\"null\",\"mode\":\"sync\",\"batch\":1,\"ns_per_call\":%.1f}\n", sync_null());
    for (int i = 0; i < nb; i++)
        printf("{\"call\":\"null\",\"mode\":\"batched\",\"batch\":%d,\"ns_per_call\":%.1f}\n",
               batches[i], uring_null(batches[i], 0));
    for (int i = 0; i < nb; i++)
        printf("{\"call\":\"null\",\"mode\":\"sqpoll\",\"batch\":%d,\"ns_per_call\":%.1f}\n",
               batches[i], uring_null(batches[i], 1));

    tcp_pair();
    pthread_t th;
    pthread_create(&th, NULL, drain, NULL);
    printf("{\"call\":\"send40\",\"mode\":\"sync\",\"batch\":1,\"ns_per_call\":%.1f}\n", sync_send());
    for (int i = 0; i < nb; i++)
        printf("{\"call\":\"send40\",\"mode\":\"batched\",\"batch\":%d,\"ns_per_call\":%.1f}\n",
               batches[i], uring_send(batches[i], 0));
    for (int i = 0; i < nb; i++)
        printf("{\"call\":\"send40\",\"mode\":\"sqpoll\",\"batch\":%d,\"ns_per_call\":%.1f}\n",
               batches[i], uring_send(batches[i], 1));
    atomic_store(&rx_stop, 1);
    shutdown(tx_fd, SHUT_WR);
    pthread_join(th, NULL);
    return 0;
}
