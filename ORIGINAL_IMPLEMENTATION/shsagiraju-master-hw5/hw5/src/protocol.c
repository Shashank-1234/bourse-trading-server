#include <stdlib.h>
#include <stdio.h>
#include <sys/time.h>

#include "protocol.h"
#include "debug.h"
#include "csapp.h"

#ifdef DEBUG
static const char *pkt_type_to_str(BRS_PACKET_TYPE t) {
	switch(t) {
		case BRS_NO_PKT: return "NO_PKT";
		case BRS_LOGIN_PKT: return "LOGIN";
		case BRS_STATUS_PKT: return "STATUS";
		case BRS_DEPOSIT_PKT: return "DEPOSIT";
		case BRS_WITHDRAW_PKT: return "WITHDRAW";
		case BRS_ESCROW_PKT: return "ESCROW";
		case BRS_RELEASE_PKT: return "RELEASE";
		case BRS_BUY_PKT: return "BUY";
		case BRS_SELL_PKT: return "SELL";
		case BRS_CANCEL_PKT: return "CANCEL";
		case BRS_ACK_PKT: return "ACK";
		case BRS_NACK_PKT: return "NACK";
		case BRS_BOUGHT_PKT: return "BOUGHT";
		case BRS_SOLD_PKT: return "SOLD";
		case BRS_POSTED_PKT: return "POSTED";
		case BRS_CANCELED_PKT: return "CANCELED";
		case BRS_TRADED_PKT: return "TRADED";
		default: return "UNKNOWN";
	}
}

static double ts() {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec / 1e6;
}


static void print_login(void *p, uint16_t len) {
	debug(", user='%.*s'", len, (char*)p);
}

static void print_ack(void *p, uint16_t len) {
	if (len != sizeof(BRS_STATUS_INFO)) return;
	BRS_STATUS_INFO *s = p;
	debug(", balance=%u, inventory=%u, bid=%u, ask=%u, last=%u, order=%u",
		ntohl(s->balance), ntohl(s->inventory), ntohl(s->bid),
		ntohl(s->ask), ntohl(s->last), ntohl(s->orderid));
}

static void print_escrow(void *p, uint16_t len) {
	BRS_ESCROW_INFO *e = p;
	debug(", quantity=%u", ntohl(e->quantity));
}

static void print_funds(void *p, uint16_t len) {
	BRS_FUNDS_INFO *f = p;
	debug(", amount=%u", ntohl(f->amount));
}

struct printer_entry {
	BRS_PACKET_TYPE type;
	void (*fn)(void*, uint16_t);
};

static struct printer_entry printers[] = {
	{BRS_LOGIN_PKT,    print_login},
	{BRS_ACK_PKT,      print_ack},
	{BRS_ESCROW_PKT,   print_escrow},
	{BRS_RELEASE_PKT,  print_escrow},
	{BRS_DEPOSIT_PKT,  print_funds},
	{BRS_WITHDRAW_PKT, print_funds},
};

static void print_payload(BRS_PACKET_TYPE t, void *payload, uint16_t len) {
	for (size_t i = 0; i < sizeof(printers)/sizeof(printers[0]); i++) {
		if (printers[i].type == t) {
			printers[i].fn(payload, len);
			return;
		}
	}
}


static void log_packet(const char *dir, BRS_PACKET_HEADER *h, void *p) {
	uint16_t len = ntohs(h->size);
	debug("%s %.9f: type=%s, size=%d",
	        dir, ts(), pkt_type_to_str(h->type), len);

	if (len == 0) {
		debug(" (no payload)");
		return;
	}

	print_payload(h->type, p, len);
}
#endif



int proto_send_packet(int fd, BRS_PACKET_HEADER *hdr, void *payload) {
	uint16_t len = ntohs(hdr->size);
	// #ifdef DEBUG
	// log_packet("=>", hdr, payload);
// #endif

	if (rio_writen(fd, hdr, sizeof(*hdr)) != sizeof(*hdr))
		return -1;

	if (len && payload) {
		if (rio_writen(fd, payload, len) != len)
			return -1;
	}
	return 0;
}

int proto_recv_packet(int fd, BRS_PACKET_HEADER *hdr, void **payloadp) {
	ssize_t n = rio_readn(fd, hdr, sizeof(*hdr));
	if (n <= 0) return -1;
	if (n != sizeof(*hdr)) { errno = EIO; return -1; }

	uint16_t len = ntohs(hdr->size);

	if (len) {
		*payloadp = malloc(len);
		if (*payloadp == NULL) return -1;
		n = rio_readn(fd, *payloadp, len);
		if (n != len) {
		    free(*payloadp);
		    *payloadp = NULL;
		    if (n >= 0) errno = EIO;
		    return -1;
		}
	} else {
		*payloadp = NULL;
	}

	// #ifdef DEBUG
	// log_packet("<=", hdr, *payloadp);
// #endif
	return 0;
}
