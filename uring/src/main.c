/*
 * Bourse server on io_uring: FlexSC-style exception-less, batched syscalls.
 *
 * Mapping from FlexSC (Soares & Stumm, OSDI 2010) to this server:
 *
 *   FlexSC syscall pages      -> io_uring submission/completion rings
 *   syscall batching          -> every RECV re-arm and SEND produced while
 *                                handling one batch of completions is
 *                                submitted by a single io_uring_enter
 *   exception-less submission -> with -s (SQPOLL) a kernel thread polls the
 *                                ring, so submitting needs no syscall at all
 *   core specialization       -> -s -C <cpu> pins that kernel thread to its
 *                                own core while this thread runs user code
 *   FlexSC-Threads (M-on-N)   -> one event-loop thread serves every
 *                                connection; no thread per client
 *
 * Usage: bourse -p <port> [-s] [-C sq_cpu] [-L loop_cpu] [-I sq_idle_ms]
 *               [-o out_limit_bytes] [-q queue_depth]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <getopt.h>
#include <liburing.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "account.h"
#include "conn.h"
#include "exchange.h"
#include "trader.h"

EXCHANGE *exchange;

/* ------------------------------------------------------------------ state */
static struct io_uring ring;
static int sqpoll;
static size_t out_limit = 4u << 20;      /* per-connection outbound cap (slow-consumer policy) */
static CONN **conns;                     /* indexed by fd */
static int nconns_cap;
static CONN *dirty_head;
static int listen_fd, sig_fd;
static int accept_armed;

static struct {
    unsigned long long loops, enters, sqes, cqes, sends, recvs, accepts;
    unsigned long long accept_errors, slow_consumer_drops, bytes_out;
} st;

enum { OP_RECV = 1, OP_SEND = 2, OP_CLOSE = 3 };
#define UD_ACCEPT  1ull
#define UD_SIGNAL  2ull
#define UD_TIMER   3ull
#define UD_OP_MASK 7ull

static struct signalfd_siginfo sig_info;
static struct __kernel_timespec accept_backoff = { .tv_sec = 0, .tv_nsec = 50 * 1000 * 1000 };

/* ------------------------------------------------------------- utilities */
void conn_stamp(BRS_PACKET_HEADER *hdr, uint8_t type, uint16_t size) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    memset(hdr, 0, sizeof *hdr);
    hdr->type = type;
    hdr->size = htons(size);
    hdr->timestamp_sec = htonl((uint32_t)ts.tv_sec);
    hdr->timestamp_nsec = htonl((uint32_t)ts.tv_nsec);
}

static inline void cpu_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__)
    __builtin_ia32_pause();
#endif
}

static struct io_uring_sqe *get_sqe(void) {
    struct io_uring_sqe *sqe = io_uring_get_sqe(&ring);
    while (!sqe) {                       /* SQ full: push what we have, then retry */
        int n = io_uring_submit(&ring);
        if (n > 0) st.sqes += (unsigned)n;
        st.enters++;
        sqe = io_uring_get_sqe(&ring);
    }
    return sqe;
}

static int buf_reserve(BUF *b, size_t need) {
    if (b->cap >= need) return 0;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < need) cap *= 2;
    char *d = realloc(b->data, cap);
    if (!d) return -1;
    b->data = d;
    b->cap = cap;
    return 0;
}

static CONN *conn_get(int fd) {
    return (fd >= 0 && fd < nconns_cap) ? conns[fd] : NULL;
}

static void arm_recv(CONN *c);
static void conn_abort(CONN *c, const char *why);

int conn_enqueue(int fd, const BRS_PACKET_HEADER *hdr, const void *payload) {
    CONN *c = conn_get(fd);
    if (!c || c->closing) return -1;
    size_t plen = ntohs(hdr->size), total = sizeof *hdr + (payload ? plen : 0);
    size_t queued = c->out.len + (c->wire.len - c->wire_off);
    if (queued + total > out_limit) {    /* the client stopped reading: drop it, not the exchange */
        st.slow_consumer_drops++;
        conn_abort(c, "slow consumer");
        return -1;
    }
    if (buf_reserve(&c->out, c->out.len + total) < 0) {
        conn_abort(c, "out of memory");
        return -1;
    }
    memcpy(c->out.data + c->out.len, hdr, sizeof *hdr);
    if (payload && plen) memcpy(c->out.data + c->out.len + sizeof *hdr, payload, plen);
    c->out.len += total;
    if (!c->dirty) {
        c->dirty = 1;
        c->next_dirty = dirty_head;
        dirty_head = c;
    }
    return 0;
}

static void send_nack_fd(int fd) {
    BRS_PACKET_HEADER h;
    conn_stamp(&h, BRS_NACK_PKT, 0);
    conn_enqueue(fd, &h, NULL);
}

/* ------------------------------------------------------ connection life */
static void conn_free_if_idle(CONN *c) {
    /* Still on the dirty list? flush_dirty() will come back and free it. */
    if (!c->closing || c->recv_inflight || c->send_inflight || c->dirty) return;
    struct io_uring_sqe *sqe = get_sqe();     /* close is batched like everything else */
    io_uring_prep_close(sqe, c->fd);
    io_uring_sqe_set_data64(sqe, UD_OP_MASK);  /* completion ignored */
    conns[c->fd] = NULL;
    free(c->in);
    free(c->out.data);
    free(c->wire.data);
    free(c);
}

static void conn_close(CONN *c) {
    if (!c->closing) c->closing = 1;
    if (c->trader) {                     /* logout is deferred to here, never mid-broadcast */
        trader_logout(c->trader);
        c->trader = NULL;
    }
    conn_free_if_idle(c);
}

static void conn_abort(CONN *c, const char *why) {
    if (c->closing) return;
    fprintf(stderr, "bourse: dropping fd %d: %s\n", c->fd, why);
    c->closing = 1;
    shutdown(c->fd, SHUT_RDWR);          /* completes the pending RECV with 0 */
}

static CONN *conn_new(int fd) {
    if (fd >= nconns_cap) {
        int cap = nconns_cap ? nconns_cap : 1024;
        while (cap <= fd) cap *= 2;
        CONN **n = realloc(conns, (size_t)cap * sizeof *n);
        if (!n) return NULL;
        memset(n + nconns_cap, 0, (size_t)(cap - nconns_cap) * sizeof *n);
        conns = n;
        nconns_cap = cap;
    }
    CONN *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fd = fd;
    c->in_cap = 4096;
    if (!(c->in = malloc(c->in_cap))) { free(c); return NULL; }
    conns[fd] = c;
    return c;
}

static void arm_recv(CONN *c) {
    if (c->closing || c->recv_inflight) return;
    if (c->in_cap - c->in_len < 512) {
        size_t cap = c->in_cap * 2;
        char *d = realloc(c->in, cap);
        if (!d) { conn_abort(c, "out of memory"); return; }
        c->in = d;
        c->in_cap = cap;
    }
    struct io_uring_sqe *sqe = get_sqe();
    io_uring_prep_recv(sqe, c->fd, c->in + c->in_len, c->in_cap - c->in_len, 0);
    io_uring_sqe_set_data64(sqe, (uint64_t)(uintptr_t)c | OP_RECV);
    c->recv_inflight = 1;
    st.recvs++;
}

static void arm_send(CONN *c) {
    if (c->send_inflight || c->closing) return;
    if (c->wire_off == c->wire.len) {    /* previous send fully done: swap buffers */
        if (c->out.len == 0) return;
        BUF t = c->wire;
        c->wire = c->out;
        c->out = t;
        c->out.len = 0;
        c->wire_off = 0;
    }
    struct io_uring_sqe *sqe = get_sqe();
    io_uring_prep_send(sqe, c->fd, c->wire.data + c->wire_off, c->wire.len - c->wire_off, MSG_NOSIGNAL);
    io_uring_sqe_set_data64(sqe, (uint64_t)(uintptr_t)c | OP_SEND);
    c->send_inflight = 1;
    st.sends++;
}

static void arm_accept(void) {
    struct io_uring_sqe *sqe = get_sqe();
    io_uring_prep_multishot_accept(sqe, listen_fd, NULL, NULL, 0);
    io_uring_sqe_set_data64(sqe, UD_ACCEPT);
    accept_armed = 1;
}

/* ------------------------------------------------------- request handler */
static void fill_status_info(TRADER *t, BRS_STATUS_INFO *info) {
    memset(info, 0, sizeof *info);
    exchange_get_status(exchange, trader_get_account(t), info);
}

static void ack_status(TRADER *t, orderid_t oid, quantity_t qty, int with_ids) {
    BRS_STATUS_INFO s;
    fill_status_info(t, &s);
    if (with_ids) { s.orderid = htonl(oid); s.quantity = htonl(qty); }
    trader_send_ack(t, &s);
}

static void broadcast_posted(orderid_t buyer, orderid_t seller, quantity_t q, funds_t p) {
    BRS_PACKET_HEADER pkt;
    BRS_NOTIFY_INFO n = { htonl(buyer), htonl(seller), htonl(q), htonl(p) };
    conn_stamp(&pkt, BRS_POSTED_PKT, sizeof n);
    trader_broadcast_packet(&pkt, &n);
}

/* Same request semantics as the original server.c, packet for packet. */
static void handle_packet(CONN *c, const BRS_PACKET_HEADER *hdr, const char *payload) {
    uint16_t len = ntohs(hdr->size);
    union { BRS_FUNDS_INFO f; BRS_ESCROW_INFO e; BRS_ORDER_INFO o; BRS_CANCEL_INFO c; char raw[16]; } u;
    memset(&u, 0, sizeof u);
    memcpy(&u, payload, len < sizeof u ? len : sizeof u);    /* aligned copy */

    if (!c->trader) {
        if (hdr->type == BRS_LOGIN_PKT) {
            char *name = malloc((size_t)len + 1);
            if (name) {
                memcpy(name, payload, len);
                name[len] = '\0';
                c->trader = trader_login(c->fd, name);
                free(name);
            }
            if (c->trader) trader_send_ack(c->trader, NULL);
            else send_nack_fd(c->fd);
        } else {
            send_nack_fd(c->fd);
        }
        return;
    }

    TRADER *t = c->trader;
    ACCOUNT *acct = trader_get_account(t);
    switch (hdr->type) {
    case BRS_STATUS_PKT:
        ack_status(t, 0, 0, 0);
        break;
    case BRS_DEPOSIT_PKT:
        if (len < sizeof(BRS_FUNDS_INFO)) { trader_send_nack(t); break; }
        account_increase_balance(acct, ntohl(u.f.amount));
        ack_status(t, 0, 0, 0);
        break;
    case BRS_WITHDRAW_PKT:
        if (len < sizeof(BRS_FUNDS_INFO) || account_decrease_balance(acct, ntohl(u.f.amount)) != 0)
            trader_send_nack(t);
        else
            ack_status(t, 0, 0, 0);
        break;
    case BRS_ESCROW_PKT:
        if (len < sizeof(BRS_ESCROW_INFO)) { trader_send_nack(t); break; }
        account_increase_inventory(acct, ntohl(u.e.quantity));
        ack_status(t, 0, 0, 0);
        break;
    case BRS_RELEASE_PKT:
        if (len < sizeof(BRS_ESCROW_INFO) || account_decrease_inventory(acct, ntohl(u.e.quantity)) != 0)
            trader_send_nack(t);
        else
            ack_status(t, 0, 0, 0);
        break;
    case BRS_BUY_PKT:
    case BRS_SELL_PKT: {
        if (len < sizeof(BRS_ORDER_INFO)) { trader_send_nack(t); break; }
        quantity_t q = ntohl(u.o.quantity);
        funds_t p = ntohl(u.o.price);
        int buy = hdr->type == BRS_BUY_PKT;
        orderid_t oid = buy ? exchange_post_buy(exchange, t, q, p) : exchange_post_sell(exchange, t, q, p);
        if (!oid) { trader_send_nack(t); break; }
        broadcast_posted(buy ? oid : 0, buy ? 0 : oid, q, p);
        BRS_STATUS_INFO s;
        fill_status_info(t, &s);
        s.orderid = htonl(oid);
        trader_send_ack(t, &s);
        break;
    }
    case BRS_CANCEL_PKT: {
        if (len < sizeof(BRS_CANCEL_INFO)) { trader_send_nack(t); break; }
        orderid_t oid = ntohl(u.c.order);
        quantity_t q = 0;
        if (exchange_cancel(exchange, t, oid, &q) == 0) ack_status(t, oid, q, 1);
        else trader_send_nack(t);
        break;
    }
    default:                              /* includes a second LOGIN */
        trader_send_nack(t);
    }
}

/* Parse every complete packet in the receive buffer (handles pipelining). */
static void process_input(CONN *c) {
    size_t off = 0;
    while (!c->closing && c->in_len - off >= sizeof(BRS_PACKET_HEADER)) {
        BRS_PACKET_HEADER hdr;
        memcpy(&hdr, c->in + off, sizeof hdr);
        size_t need = sizeof hdr + ntohs(hdr.size);
        if (c->in_len - off < need) {
            if (need > c->in_cap) {          /* grow for a large payload (max 64 KB) */
                char *d = realloc(c->in, need + 4096);
                if (!d) { conn_abort(c, "out of memory"); return; }
                c->in = d;
                c->in_cap = need + 4096;
            }
            break;
        }
        handle_packet(c, &hdr, c->in + off + sizeof hdr);
        off += need;
    }
    if (off) {
        memmove(c->in, c->in + off, c->in_len - off);
        c->in_len -= off;
    }
}

/* ------------------------------------------------------------ completions */
static int shutting_down;

static void on_cqe(struct io_uring_cqe *cqe) {
    uint64_t ud = io_uring_cqe_get_data64(cqe);
    int res = cqe->res;

    if (ud == UD_ACCEPT) {
        if (res >= 0) {
            int one = 1;
            setsockopt(res, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            CONN *c = conn_new(res);
            if (c) arm_recv(c);
            else close(res);
            st.accepts++;
        } else if (res != -ECANCELED) {
            if (st.accept_errors++ == 0 || res != -EMFILE)
                fprintf(stderr, "bourse: accept: %s (backing off, still serving)\n", strerror(-res));
        }
        if (!(cqe->flags & IORING_CQE_F_MORE)) {   /* multishot ended (e.g. EMFILE): retry later */
            accept_armed = 0;
            if (!shutting_down) {
                struct io_uring_sqe *sqe = get_sqe();
                io_uring_prep_timeout(sqe, &accept_backoff, 0, 0);
                io_uring_sqe_set_data64(sqe, UD_TIMER);
            }
        }
        return;
    }
    if (ud == UD_TIMER) { if (!shutting_down && !accept_armed) arm_accept(); return; }
    if (ud == UD_SIGNAL) { shutting_down = 1; return; }
    if (ud == UD_OP_MASK) return;          /* close completion */

    CONN *c = (CONN *)(uintptr_t)(ud & ~UD_OP_MASK);
    switch (ud & UD_OP_MASK) {
    case OP_RECV:
        c->recv_inflight = 0;
        if (res <= 0) { conn_close(c); return; }
        c->in_len += (size_t)res;
        process_input(c);
        if (c->closing) conn_close(c);
        else arm_recv(c);
        break;
    case OP_SEND:
        c->send_inflight = 0;
        if (res < 0) { c->closing = 1; conn_close(c); return; }
        c->wire_off += (size_t)res;
        st.bytes_out += (unsigned)res;
        if (c->closing) { conn_close(c); return; }
        if (c->wire_off < c->wire.len || c->out.len) {   /* short send or more queued */
            if (!c->dirty) { c->dirty = 1; c->next_dirty = dirty_head; dirty_head = c; }
        }
        break;
    }
}

static void flush_dirty(void) {
    CONN *c = dirty_head;
    dirty_head = NULL;
    while (c) {
        CONN *next = c->next_dirty;
        c->dirty = 0;
        if (c->closing) conn_close(c);
        else if (c->send_inflight) {       /* re-queue: send again when this one completes */
            c->dirty = 1;
            c->next_dirty = dirty_head;
            dirty_head = c;
        } else arm_send(c);
        c = next;
    }
}

/* ------------------------------------------------------------------ main */
static int open_listener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
        bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 1024) < 0) {
        perror("bourse: listen");
        exit(EXIT_FAILURE);
    }
    return fd;
}

static void pin_self(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof set, &set) < 0) perror("bourse: sched_setaffinity");
}

static void print_stats(void) {
    fprintf(stderr,
            "bourse-uring stats: loops=%llu enters=%llu sqes=%llu cqes=%llu sends=%llu recvs=%llu "
            "accepts=%llu accept_errors=%llu slow_consumer_drops=%llu bytes_out=%llu "
            "sqes_per_enter=%.2f cqes_per_loop=%.2f mode=%s\n",
            st.loops, st.enters, st.sqes, st.cqes, st.sends, st.recvs, st.accepts, st.accept_errors,
            st.slow_consumer_drops, st.bytes_out, st.enters ? (double)st.sqes / st.enters : 0,
            st.loops ? (double)st.cqes / st.loops : 0, sqpoll ? "sqpoll" : "batched");
}

int main(int argc, char **argv) {
    int port = -1, opt, sq_cpu = -1, loop_cpu = -1, sq_idle = 2000;
    unsigned qd = 4096;
    while ((opt = getopt(argc, argv, "p:sC:L:I:o:q:")) != -1) {
        switch (opt) {
        case 'p': port = atoi(optarg); break;
        case 's': sqpoll = 1; break;
        case 'C': sq_cpu = atoi(optarg); break;
        case 'L': loop_cpu = atoi(optarg); break;
        case 'I': sq_idle = atoi(optarg); break;
        case 'o': out_limit = strtoull(optarg, NULL, 10); break;
        case 'q': qd = (unsigned)atoi(optarg); break;
        default:
            fprintf(stderr, "Usage: %s -p <port> [-s] [-C sq_cpu] [-L loop_cpu] [-I sq_idle_ms] "
                            "[-o out_limit] [-q queue_depth]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }
    if (port < 0) { fprintf(stderr, "Usage: %s -p <port>\n", argv[0]); return EXIT_FAILURE; }
    if (loop_cpu >= 0) pin_self(loop_cpu);

    /* Signals are read through the ring in normal context, not in a handler. */
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    signal(SIGPIPE, SIG_IGN);
    sig_fd = signalfd(-1, &mask, SFD_CLOEXEC);

    struct io_uring_params p;
    memset(&p, 0, sizeof p);
    p.flags = IORING_SETUP_CQSIZE;
    p.cq_entries = qd * 4;
    if (sqpoll) {
        p.flags |= IORING_SETUP_SQPOLL;
        p.sq_thread_idle = (unsigned)sq_idle;
        if (sq_cpu >= 0) { p.flags |= IORING_SETUP_SQ_AFF; p.sq_thread_cpu = (unsigned)sq_cpu; }
    } else {
        p.flags |= IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
    }
    int rc = io_uring_queue_init_params(qd, &ring, &p);
    if (rc == -EINVAL && !sqpoll) {        /* older kernel: plain ring */
        p.flags = IORING_SETUP_CQSIZE;
        rc = io_uring_queue_init_params(qd, &ring, &p);
    }
    if (rc < 0) { fprintf(stderr, "bourse: io_uring_queue_init: %s\n", strerror(-rc)); return EXIT_FAILURE; }

    if (accounts_init() < 0 || traders_init() < 0 || !(exchange = exchange_init())) {
        fprintf(stderr, "bourse: module init failed\n");
        return EXIT_FAILURE;
    }
    listen_fd = open_listener(port);
    arm_accept();
    struct io_uring_sqe *sqe = get_sqe();
    io_uring_prep_read(sqe, sig_fd, &sig_info, sizeof sig_info, 0);
    io_uring_sqe_set_data64(sqe, UD_SIGNAL);
    fprintf(stderr, "bourse-uring listening on %d (%s%s)\n", port, sqpoll ? "sqpoll" : "batched",
            sqpoll && sq_cpu >= 0 ? ", sq thread pinned" : "");

    while (!shutting_down) {
        exchange_match(exchange);          /* one matching pass per batch of requests */
        flush_dirty();
        /* One kernel crossing: submit every queued SQE and wait for >= 1 CQE.
         * Under SQPOLL submission costs nothing; we only enter to sleep. */
        int n;
        if (sqpoll) {
            n = io_uring_submit(&ring);    /* no syscall unless the SQ thread is asleep */
            for (int spin = 0; spin < 4000 && io_uring_cq_ready(&ring) == 0; spin++) cpu_relax();
            if (io_uring_cq_ready(&ring) == 0) {   /* nothing ready: sleep in the kernel */
                struct io_uring_cqe *w;
                st.enters++;
                io_uring_wait_cqe(&ring, &w);
            }
        } else {
            n = io_uring_submit_and_wait(&ring, 1);
            st.enters++;
        }
        if (n > 0) st.sqes += (unsigned)n;
        st.loops++;

        unsigned head, count = 0;
        struct io_uring_cqe *cqe;
        io_uring_for_each_cqe(&ring, head, cqe) {
            on_cqe(cqe);
            count++;
        }
        io_uring_cq_advance(&ring, count);
        st.cqes += count;
    }

    /* Graceful shutdown, in normal context. */
    for (int fd = 0; fd < nconns_cap; fd++) {
        CONN *c = conns[fd];
        if (!c) continue;
        if (c->trader) trader_logout(c->trader);
        close(fd);
        free(c->in); free(c->out.data); free(c->wire.data); free(c);
    }
    free(conns);
    close(listen_fd);
    io_uring_queue_exit(&ring);
    exchange_fini(exchange);
    traders_fini();
    accounts_fini();
    print_stats();
    return EXIT_SUCCESS;
}
