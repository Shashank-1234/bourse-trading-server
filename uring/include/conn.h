/*
 * Per-connection state for the io_uring event loop.
 *
 * Outbound data is never written synchronously. trader_send_packet() appends
 * the encoded packet to `out`; once per loop iteration every connection with
 * pending bytes gets one SEND submitted, and all of those SENDs (plus the
 * re-armed RECVs) reach the kernel in a single io_uring_enter, or with no
 * syscall at all under SQPOLL. That is FlexSC's batching applied to this
 * server's dominant syscall.
 */
#ifndef CONN_H
#define CONN_H

#include <stddef.h>
#include "protocol.h"
#include "trader.h"

typedef struct {
    char *data;
    size_t len, cap;
} BUF;

typedef struct conn {
    int fd;
    int closing;                 /* read side finished or connection aborted */
    int recv_inflight, send_inflight;
    int dirty;                   /* on the dirty list: has bytes in `out` */
    TRADER *trader;              /* NULL until LOGIN succeeds */
    char *in;                    /* receive buffer (partial packets kept) */
    size_t in_len, in_cap;
    BUF out;                     /* accumulating; owned by user space */
    BUF wire;                    /* being sent; owned by the kernel until its CQE */
    size_t wire_off;             /* bytes of `wire` already sent (short sends) */
    struct conn *next_dirty;
} CONN;

/* Queue one packet for the connection on fd. Returns 0, or -1 if the
 * connection is gone or was just dropped as a slow consumer. */
int conn_enqueue(int fd, const BRS_PACKET_HEADER *hdr, const void *payload);

/* Fill in a header with the current time (vDSO clock: no syscall). */
void conn_stamp(BRS_PACKET_HEADER *hdr, uint8_t type, uint16_t size);

/* Synchronous-matching entry point (see exchange.c). */
struct exchange;
int exchange_match(struct exchange *xchg);

#endif
