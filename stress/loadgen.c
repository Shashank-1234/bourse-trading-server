/*
 * loadgen: closed-loop load generator for the Bourse server.
 *
 * Each client thread owns one TCP connection and one trader account. It sends
 * one request, waits for the ACK/NACK, records the round-trip latency, and
 * repeats. Asynchronous notifications (POSTED, TRADED, ...) that arrive while
 * waiting are counted and skipped.
 *
 * Modes (-m):
 *   mixed       random BUY/SELL around a mid price plus CANCELs (default).
 *               At the end every client cancels its open orders and the
 *               tool checks conservation: total balance == total deposited
 *               and total inventory == total escrowed, with an empty book.
 *   status      STATUS only (measures the read path).
 *   postcancel  non-crossing BUY then CANCEL of that order.
 *
 * -D <n> prefills the book with n resting, non-crossing orders from a
 * separate "maker" connection before the measured run (status/postcancel).
 *
 * Output: one JSON object on stdout. Exit 0 = ran and invariants held,
 * 1 = invariant violated or clients lost their connection, 2 = setup error.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "protocol.h"

/* ---------- config ---------- */
static int   g_port = 3333;
static int   g_clients = 8;
static double g_duration = 5.0;
static const char *g_mode = "mixed";
static int   g_depth = 0;
static unsigned g_seed = 1;
static const char *g_prefix = "lg";
static uint32_t g_mid = 1000, g_spread = 20, g_cancel_pct = 20;
static uint32_t g_funds = 100000000, g_inventory = 1000000;

/* ---------- time ---------- */
static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* ---------- log-linear latency histogram (~1.5% resolution) ---------- */
#define SUB 64
#define NB (SUB * 48)
typedef struct { uint64_t c[NB]; uint64_t n, max, sum; } hist_t;

static int hidx(uint64_t v) {
    if (v < SUB) return (int)v;
    int e = 63 - __builtin_clzll(v);
    int i = (e - 5) * SUB + (int)((v >> (e - 6)) & (SUB - 1));
    return i < NB ? i : NB - 1;
}
static uint64_t hval(int i) {          /* upper bound of bucket i, in ns */
    if (i < SUB) return (uint64_t)i;
    int e = i / SUB + 5, m = i % SUB;
    return (uint64_t)(SUB + m + 1) << (e - 6);
}
static void hadd(hist_t *h, uint64_t v) { h->c[hidx(v)]++; h->n++; h->sum += v; if (v > h->max) h->max = v; }
static void hmerge(hist_t *a, const hist_t *b) {
    for (int i = 0; i < NB; i++) a->c[i] += b->c[i];
    a->n += b->n; a->sum += b->sum; if (b->max > a->max) a->max = b->max;
}
static double hpct_us(const hist_t *h, double p) {
    if (h->n == 0) return 0;
    uint64_t target = (uint64_t)ceil(p * (double)h->n), acc = 0;
    if (target == 0) target = 1;
    for (int i = 0; i < NB; i++) {
        acc += h->c[i];
        if (acc >= target) { uint64_t v = hval(i); return (v > h->max ? h->max : v) / 1000.0; }
    }
    return h->max / 1000.0;
}

/* ---------- client ---------- */
#define MAX_OPEN 8192
typedef struct {
    int id, fd, failed;
    char name[48];
    unsigned seed;
    hist_t hist;
    uint64_t ops, nacks, cancel_nacks, rx_bytes;
    uint64_t notif[32];
    uint64_t deposited, escrowed;
    BRS_STATUS_INFO final;
    int have_final;
    orderid_t open[MAX_OPEN];
    int nopen;
} client_t;

static int readn(int fd, void *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, (char *)buf + got, n - got);
        if (r == 0) return -1;
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        got += (size_t)r;
    }
    return 0;
}
static int writen(int fd, const void *buf, size_t n) {
    size_t put = 0;
    while (put < n) {
        ssize_t r = send(fd, (const char *)buf + put, n - put, MSG_NOSIGNAL);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        put += (size_t)r;
    }
    return 0;
}

/* Read one packet. Returns its type, or -1 on EOF/error. */
static int recv_pkt(client_t *c, void *payload, size_t cap, uint16_t *len_out) {
    BRS_PACKET_HEADER h;
    if (readn(c->fd, &h, sizeof h) < 0) return -1;
    uint16_t len = ntohs(h.size);
    char tmp[65536];
    if (len && readn(c->fd, len <= cap ? payload : tmp, len) < 0) return -1;
    c->rx_bytes += sizeof h + len;
    if (len_out) *len_out = len;
    return h.type;
}

static int send_req(client_t *c, uint8_t type, const void *payload, uint16_t len) {
    char buf[sizeof(BRS_PACKET_HEADER) + 256];
    BRS_PACKET_HEADER h;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    memset(&h, 0, sizeof h);
    h.type = type;
    h.size = htons(len);
    h.timestamp_sec = htonl((uint32_t)ts.tv_sec);
    h.timestamp_nsec = htonl((uint32_t)ts.tv_nsec);
    memcpy(buf, &h, sizeof h);
    if (len) memcpy(buf + sizeof h, payload, len);
    return writen(c->fd, buf, sizeof h + len);   /* one write: no client-side Nagle effects */
}

/* Wait for ACK (1) / NACK (0); skip and count notifications. -1 on error. */
static int wait_resp(client_t *c, BRS_STATUS_INFO *out) {
    for (;;) {
        char p[256]; uint16_t len = 0;
        int t = recv_pkt(c, p, sizeof p, &len);
        if (t < 0) return -1;
        if (t == BRS_ACK_PKT) {
            if (out) { memset(out, 0, sizeof *out); if (len == sizeof *out) memcpy(out, p, len); }
            return 1;
        }
        if (t == BRS_NACK_PKT) return 0;
        if (t < 32) c->notif[t]++;
    }
}

static int request(client_t *c, uint8_t type, const void *payload, uint16_t len,
                   BRS_STATUS_INFO *out, int timed) {
    uint64_t t0 = now_ns();
    if (send_req(c, type, payload, len) < 0) return -1;
    int r = wait_resp(c, out);
    if (r >= 0 && timed) { hadd(&c->hist, now_ns() - t0); c->ops++; if (r == 0) c->nacks++; }
    return r;
}

/* Drain whatever the server sends for up to `ms` of quiet. */
static void drain(client_t *c, int ms) {
    if (c->fd < 0 || c->failed) { usleep(ms * 1000); return; }
    struct pollfd p = { .fd = c->fd, .events = POLLIN };
    while (poll(&p, 1, ms) > 0) {
        char buf[256]; uint16_t len;
        int t = recv_pkt(c, buf, sizeof buf, &len);
        if (t < 0) { c->failed = 2; return; }
        if (t < 32) c->notif[t]++;
        ms = 0;
    }
}

/* Barrier that keeps reading the socket, so a waiting client never becomes
 * a "slow reader" that stalls the server's broadcasts. */
static atomic_int phase_count[8];
static void barrier(client_t *c, int phase) {
    atomic_fetch_add(&phase_count[phase], 1);
    while (atomic_load(&phase_count[phase]) < g_clients) drain(c, 2);
}

static int connect_server(void) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)g_port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    for (int tries = 0; tries < 250; tries++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) {
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            return fd;
        }
        close(fd);
        usleep(20000);
    }
    return -1;
}

static int setup(client_t *c, uint32_t funds, uint32_t inv) {
    if ((c->fd = connect_server()) < 0) return -1;
    if (request(c, BRS_LOGIN_PKT, c->name, (uint16_t)strlen(c->name), NULL, 0) != 1) return -1;
    BRS_FUNDS_INFO f = { htonl(funds) };
    BRS_ESCROW_INFO e = { htonl(inv) };
    if (funds && request(c, BRS_DEPOSIT_PKT, &f, sizeof f, NULL, 0) != 1) return -1;
    if (inv && request(c, BRS_ESCROW_PKT, &e, sizeof e, NULL, 0) != 1) return -1;
    c->deposited = funds; c->escrowed = inv;
    return 0;
}

static atomic_int g_go;
static uint64_t g_deadline;

static int do_cancel(client_t *c, int idx, int timed) {
    BRS_CANCEL_INFO ci = { htonl(c->open[idx]) };
    c->open[idx] = c->open[--c->nopen];
    int r = request(c, BRS_CANCEL_PKT, &ci, sizeof ci, NULL, timed);
    if (r == 0) c->cancel_nacks++;          /* already filled: expected */
    return r;
}

static int post(client_t *c, uint8_t type, uint32_t qty, uint32_t price, int timed) {
    BRS_ORDER_INFO o = { htonl(qty), htonl(price) };
    BRS_STATUS_INFO st;
    int r = request(c, type, &o, sizeof o, &st, timed);
    if (r == 1 && c->nopen < MAX_OPEN) c->open[c->nopen++] = ntohl(st.orderid);
    return r;
}

static void *client_main(void *arg) {
    client_t *c = arg;
    int is_mixed = !strcmp(g_mode, "mixed");
    if (setup(c, is_mixed ? g_funds : 1000000, is_mixed ? g_inventory : 0) < 0) c->failed = 1;

    barrier(c, 0);
    while (!atomic_load(&g_go)) drain(c, 1);

    while (!c->failed && now_ns() < g_deadline) {
        int r;
        if (!strcmp(g_mode, "status")) {
            r = request(c, BRS_STATUS_PKT, NULL, 0, NULL, 1);
        } else if (!strcmp(g_mode, "postcancel")) {
            r = post(c, BRS_BUY_PKT, 1, 1, 1);           /* below every resting bid */
            if (r == 1) r = do_cancel(c, c->nopen - 1, 1);
        } else {
            uint32_t roll = (uint32_t)rand_r(&c->seed) % 100;
            if ((roll < g_cancel_pct && c->nopen > 0) || c->nopen == MAX_OPEN) {
                r = do_cancel(c, rand_r(&c->seed) % c->nopen, 1);
            } else {
                uint32_t qty = 1 + (uint32_t)rand_r(&c->seed) % 10;
                uint32_t price = g_mid - g_spread + (uint32_t)rand_r(&c->seed) % (2 * g_spread + 1);
                r = post(c, (roll & 1) ? BRS_BUY_PKT : BRS_SELL_PKT, qty, price, 1);
            }
        }
        if (r < 0) c->failed = 2;
    }

    barrier(c, 1);
    /* Settle: cancel everything we still think is open. NACK = it was filled. */
    while (!c->failed && c->nopen > 0)
        if (do_cancel(c, c->nopen - 1, 0) < 0) c->failed = 2;
    barrier(c, 2);
    /* Book is now empty (every order was either filled or cancelled under the
     * exchange lock), so the account totals are final. */
    if (!c->failed && request(c, BRS_STATUS_PKT, NULL, 0, &c->final, 0) == 1) c->have_final = 1;
    barrier(c, 3);
    drain(c, 50);
    if (c->fd >= 0) close(c->fd);
    return NULL;
}

/* ---------- book prefill (maker) ---------- */
static client_t maker;
static atomic_int maker_stop;

static int prefill(int depth) {
    snprintf(maker.name, sizeof maker.name, "%s_maker", g_prefix);
    uint32_t buys = (uint32_t)(depth / 2), sells = (uint32_t)(depth - depth / 2);
    if (setup(&maker, buys * 10 + 1, sells + 1) < 0) return -1;
    /* Pipeline in batches: bids at 10, asks at 100000 -> nothing crosses. */
    int sent = 0, acked = 0;
    while (acked < depth) {
        int batch = 0;
        while (sent < depth && batch < 256) {
            BRS_ORDER_INFO o = { htonl(1), htonl(sent % 2 ? 100000 : 10) };
            if (send_req(&maker, sent % 2 ? BRS_SELL_PKT : BRS_BUY_PKT, &o, sizeof o) < 0) return -1;
            sent++; batch++;
        }
        for (int i = 0; i < batch; i++) {
            int r = wait_resp(&maker, NULL);
            if (r != 1) return -1;
            acked++;
        }
    }
    return 0;
}
static void *maker_drain(void *arg) {
    (void)arg;
    while (!atomic_load(&maker_stop)) drain(&maker, 5);
    return NULL;
}

int main(int argc, char **argv) {
    int opt;
    while ((opt = getopt(argc, argv, "p:c:d:m:D:s:n:x:")) != -1) {
        switch (opt) {
        case 'p': g_port = atoi(optarg); break;
        case 'c': g_clients = atoi(optarg); break;
        case 'd': g_duration = atof(optarg); break;
        case 'm': g_mode = optarg; break;
        case 'D': g_depth = atoi(optarg); break;
        case 's': g_seed = (unsigned)atoi(optarg); break;
        case 'n': g_prefix = optarg; break;
        case 'x': g_cancel_pct = (uint32_t)atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p port] [-c clients] [-d secs] [-m mixed|status|postcancel] "
                            "[-D depth] [-s seed] [-n prefix] [-x cancel%%]\n", argv[0]);
            return 2;
        }
    }

    uint64_t prefill_ns = 0;
    pthread_t mt;
    if (g_depth > 0) {
        uint64_t t0 = now_ns();
        if (prefill(g_depth) < 0) { fprintf(stderr, "prefill failed\n"); return 2; }
        prefill_ns = now_ns() - t0;
        pthread_create(&mt, NULL, maker_drain, NULL);
    }

    client_t *cs = calloc((size_t)g_clients, sizeof *cs);
    pthread_t *tids = calloc((size_t)g_clients, sizeof *tids);
    for (int i = 0; i < g_clients; i++) {
        cs[i].id = i; cs[i].fd = -1; cs[i].seed = g_seed * 7919u + (unsigned)i;
        snprintf(cs[i].name, sizeof cs[i].name, "%s%d", g_prefix, i);
        pthread_create(&tids[i], NULL, client_main, &cs[i]);
    }
    while (atomic_load(&phase_count[0]) < g_clients) usleep(1000);
    uint64_t start = now_ns();
    g_deadline = start + (uint64_t)(g_duration * 1e9);
    atomic_store(&g_go, 1);
    /* Window markers let a harness sample server counters over exactly
     * the measured interval. */
    fprintf(stderr, "GO\n");
    fflush(stderr);
    while (now_ns() < g_deadline) usleep(1000);
    fprintf(stderr, "END\n");
    fflush(stderr);
    for (int i = 0; i < g_clients; i++) pthread_join(tids[i], NULL);
    double elapsed = (double)(g_deadline - start) / 1e9;
    if (g_depth > 0) { atomic_store(&maker_stop, 1); pthread_join(mt, NULL); close(maker.fd); }

    hist_t *all = calloc(1, sizeof *all);
    uint64_t ops = 0, nacks = 0, cnacks = 0, rx = 0, notif[32] = {0};
    uint64_t dep = 0, esc = 0, bal = 0, inv = 0;
    int setup_failed = 0, lost = 0, finals = 0;
    uint32_t bid = 0, ask = 0;
    for (int i = 0; i < g_clients; i++) {
        client_t *c = &cs[i];
        hmerge(all, &c->hist);
        ops += c->ops; nacks += c->nacks; cnacks += c->cancel_nacks; rx += c->rx_bytes;
        for (int t = 0; t < 32; t++) notif[t] += c->notif[t];
        if (c->failed == 1) setup_failed++;
        if (c->failed == 2) lost++;
        if (c->have_final) {
            finals++;
            dep += c->deposited; esc += c->escrowed;
            bal += ntohl(c->final.balance); inv += ntohl(c->final.inventory);
            bid = ntohl(c->final.bid); ask = ntohl(c->final.ask);
        }
    }

    int check = !strcmp(g_mode, "mixed") && g_depth == 0;
    int conserved = check && finals == g_clients && bal == dep && inv == esc && bid == 0 && ask == 0;

    printf("{\"mode\":\"%s\",\"clients\":%d,\"depth\":%d,\"duration_s\":%.2f,"
           "\"ops\":%llu,\"ops_per_s\":%.0f,\"nacks\":%llu,\"cancel_nacks\":%llu,"
           "\"lat_us\":{\"mean\":%.1f,\"p50\":%.1f,\"p90\":%.1f,\"p99\":%.1f,\"p999\":%.1f,\"max\":%.1f},"
           "\"notifications\":{\"posted\":%llu,\"traded\":%llu,\"bought\":%llu,\"sold\":%llu,\"canceled\":%llu},"
           "\"rx_bytes\":%llu,\"prefill_s\":%.2f,\"setup_failed\":%d,\"lost_connection\":%d",
           g_mode, g_clients, g_depth, elapsed,
           (unsigned long long)ops, ops / elapsed, (unsigned long long)nacks, (unsigned long long)cnacks,
           all->n ? all->sum / (double)all->n / 1000.0 : 0.0, hpct_us(all, .50), hpct_us(all, .90), hpct_us(all, .99), hpct_us(all, .999), all->max / 1000.0,
           (unsigned long long)notif[BRS_POSTED_PKT], (unsigned long long)notif[BRS_TRADED_PKT],
           (unsigned long long)notif[BRS_BOUGHT_PKT], (unsigned long long)notif[BRS_SOLD_PKT],
           (unsigned long long)notif[BRS_CANCELED_PKT],
           (unsigned long long)rx, prefill_ns / 1e9, setup_failed, lost);
    if (check)
        printf(",\"invariant\":{\"conserved\":%s,\"deposited\":%llu,\"final_balance\":%llu,"
               "\"escrowed\":%llu,\"final_inventory\":%llu,\"final_bid\":%u,\"final_ask\":%u}",
               conserved ? "true" : "false", (unsigned long long)dep, (unsigned long long)bal,
               (unsigned long long)esc, (unsigned long long)inv, bid, ask);
    printf("}\n");

    if (setup_failed == g_clients) return 2;
    if (lost || (check && !conserved)) return 1;
    return 0;
}
