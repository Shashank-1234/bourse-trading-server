/*
 * Trader sessions for the io_uring server.
 *
 * Same API, registry, and reference counting as the original trader.c. Two
 * changes follow from the single-threaded event loop:
 *   - no mutexes: every call happens on the loop thread;
 *   - trader_send_packet() appends to the connection's outbound buffer
 *     instead of calling write(), so a broadcast to N traders is N memcpys,
 *     not N blocking syscalls under a global lock.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "conn.h"
#include "debug.h"
#include "trader.h"

struct trader {
    int fd;
    char *name;
    ACCOUNT *account;
    int ref_count;
    struct trader *next, *prev;
};

static TRADER *registry_head;

int traders_init(void) {
    registry_head = NULL;
    return 0;
}

void traders_fini(void) {
    TRADER *t = registry_head;
    while (t) {
        TRADER *next = t->next;
        free(t->name);
        free(t);
        t = next;
    }
    registry_head = NULL;
}

TRADER *trader_login(int fd, char *name) {
    if (name == NULL) return NULL;
    ACCOUNT *acct = account_lookup(name);
    if (acct == NULL) return NULL;

    TRADER *t = calloc(1, sizeof *t);
    if (t == NULL) return NULL;
    if ((t->name = strdup(name)) == NULL) {
        free(t);
        return NULL;
    }
    t->fd = fd;
    t->account = acct;
    t->ref_count = 1;
    t->next = registry_head;
    if (registry_head) registry_head->prev = t;
    registry_head = t;
    debug("Trader %s logged in (fd %d)", name, fd);
    return t;
}

void trader_logout(TRADER *trader) {
    if (trader == NULL) return;
    if (trader->prev) trader->prev->next = trader->next;
    else registry_head = trader->next;
    if (trader->next) trader->next->prev = trader->prev;
    trader->next = trader->prev = NULL;
    trader->fd = -1;               /* pending orders may still reference us */
    trader_unref(trader, "logout");
}

TRADER *trader_ref(TRADER *trader, char *why) {
    (void)why;
    if (trader) trader->ref_count++;
    return trader;
}

void trader_unref(TRADER *trader, char *why) {
    (void)why;
    if (trader == NULL) return;
    if (--trader->ref_count == 0) {
        free(trader->name);
        free(trader);
    }
}

ACCOUNT *trader_get_account(TRADER *trader) {
    return trader ? trader->account : NULL;
}

int trader_send_packet(TRADER *trader, BRS_PACKET_HEADER *pkt, void *data) {
    if (trader == NULL || trader->fd == -1) return -1;
    return conn_enqueue(trader->fd, pkt, data);
}

int trader_broadcast_packet(BRS_PACKET_HEADER *pkt, void *data) {
    /* Grab next first: a slow-consumer drop never unlinks during this walk
     * (logout is deferred to the loop), but be defensive anyway. */
    for (TRADER *t = registry_head, *next; t; t = next) {
        next = t->next;
        trader_send_packet(t, pkt, data);
    }
    return 0;
}

int trader_send_ack(TRADER *trader, BRS_STATUS_INFO *info) {
    BRS_PACKET_HEADER pkt;
    conn_stamp(&pkt, BRS_ACK_PKT, info ? sizeof(BRS_STATUS_INFO) : 0);
    return trader_send_packet(trader, &pkt, info);
}

int trader_send_nack(TRADER *trader) {
    BRS_PACKET_HEADER pkt;
    conn_stamp(&pkt, BRS_NACK_PKT, 0);
    return trader_send_packet(trader, &pkt, NULL);
}
