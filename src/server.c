#include <stdlib.h>
#include <stdio.h>

#include "server.h"
#include "protocol.h"
#include "trader.h"
#include "debug.h"
#include "client_registry.h"
#include "exchange.h"
#include "account.h"
#include "csapp.h"

static void fill_status_info(TRADER *trader, BRS_STATUS_INFO *info) {
	debug("Get status of exchange %p", exchange);
	memset(info, 0, sizeof(*info));
	ACCOUNT *acct = trader_get_account(trader);
	exchange_get_status(exchange, acct, info);
}

// client thread
void *brs_client_service(void *arg) {
	int fd = *(int *)arg;
	free(arg);

	Pthread_detach(Pthread_self());

	// register
	if (creg_register(client_registry, fd) < 0) {
		debug("Failed to register client fd %d", fd);
		close(fd);
		return NULL;
	}

	TRADER *trader = NULL;
	BRS_PACKET_HEADER hdr;
	void *payload = NULL;
	int logged_in = 0;

    while (1) {
        // receive packet
		if (proto_recv_packet(fd, &hdr, &payload) < 0) {
			if (payload) {
				free(payload);
				payload = NULL;
			}
			debug("Client fd %d disconnected or error", fd);
			break;
		}

		BRS_PACKET_TYPE type = hdr.type;
		debug("received packet type %d from fd %d", type, fd);

		if (!logged_in) {
            if (type == BRS_LOGIN_PKT) {
				debug("[%d] LOGIN packet received", fd);
				uint16_t payload_len = ntohs(hdr.size);
				char *name = Malloc(payload_len + 1);
				if (payload_len > 0 && payload) {
					memcpy(name, payload, payload_len);
				}
				name[payload_len] = '\0';

				debug("[%d] Login '%s'", fd, name);
				trader = trader_login(fd, name);
				free(name);
				if (trader) {
					logged_in = 1;
					trader_send_ack(trader, NULL);
					debug("client fd %d logged in successfully", fd);
				} else {
					BRS_PACKET_HEADER nack_hdr;
					memset(&nack_hdr, 0, sizeof(nack_hdr));
					nack_hdr.type = BRS_NACK_PKT;
					nack_hdr.size = htons(0);
					struct timespec ts;
					clock_gettime(CLOCK_REALTIME, &ts);
					nack_hdr.timestamp_sec = htonl(ts.tv_sec);
					nack_hdr.timestamp_nsec = htonl(ts.tv_nsec);

					proto_send_packet(fd, &nack_hdr, NULL);
				}
            } else {
				debug("Login required");

				BRS_PACKET_HEADER nack_hdr;

				memset(&nack_hdr, 0, sizeof(nack_hdr));
				nack_hdr.type = BRS_NACK_PKT;

				nack_hdr.size = htons(0);
				struct timespec ts;
				clock_gettime(CLOCK_REALTIME, &ts);
				nack_hdr.timestamp_sec = htonl(ts.tv_sec);
				nack_hdr.timestamp_nsec = htonl(ts.tv_nsec);

				proto_send_packet(fd, &nack_hdr, NULL);
            }
        } else {

            if (type == BRS_LOGIN_PKT) {
                 trader_send_nack(trader);
            } else if (type == BRS_STATUS_PKT) {
                BRS_STATUS_INFO info;
                fill_status_info(trader, &info);
                trader_send_ack(trader, &info);
            } else if (type == BRS_DEPOSIT_PKT) {
                if (payload == NULL || ntohs(hdr.size) < sizeof(BRS_FUNDS_INFO)) {
                    debug("[%d] DEPOSIT packet with invalid payload", fd);
                    trader_send_nack(trader);
                } else {
                    BRS_FUNDS_INFO *info = (BRS_FUNDS_INFO *)payload;
                    funds_t amount = ntohl(info->amount);
                    ACCOUNT *acct = trader_get_account(trader);
                    account_increase_balance(acct, amount);
                    BRS_STATUS_INFO status;
                    fill_status_info(trader, &status);
                    trader_send_ack(trader, &status);
                }
            } else if (type == BRS_WITHDRAW_PKT) {
                if (payload == NULL || ntohs(hdr.size) < sizeof(BRS_FUNDS_INFO)) {
                    debug("[%d] WITHDRAW packet with invalid payload", fd);
                    trader_send_nack(trader);
                } else {
                    BRS_FUNDS_INFO *info = (BRS_FUNDS_INFO *)payload;
                    funds_t amount = ntohl(info->amount);
                    ACCOUNT *acct = trader_get_account(trader);
                    if (account_decrease_balance(acct, amount) == 0) {
                        BRS_STATUS_INFO status;
                        fill_status_info(trader, &status);
                        trader_send_ack(trader, &status);
                    } else {
                        trader_send_nack(trader);
                    }
                }
            } else if (type == BRS_ESCROW_PKT) {
                debug("[%d] ESCROW packet received", fd);
                if (payload == NULL || ntohs(hdr.size) < sizeof(BRS_ESCROW_INFO)) {
                    debug("[%d] ESCROW packet with invalid payload", fd);
                    trader_send_nack(trader);
                } else {
                    BRS_ESCROW_INFO *info = (BRS_ESCROW_INFO *)payload;
                    quantity_t qty = ntohl(info->quantity);
                    ACCOUNT *acct = trader_get_account(trader);
                    account_increase_inventory(acct, qty);
                    BRS_STATUS_INFO status;
                    fill_status_info(trader, &status);
                    trader_send_ack(trader, &status);
                }
            } else if (type == BRS_RELEASE_PKT) {
                if (payload == NULL || ntohs(hdr.size) < sizeof(BRS_ESCROW_INFO)) {
                    debug("[%d] RELEASE packet with invalid payload", fd);
                    trader_send_nack(trader);
                } else {
                    BRS_ESCROW_INFO *info = (BRS_ESCROW_INFO *)payload;
                    quantity_t qty = ntohl(info->quantity);
                    ACCOUNT *acct = trader_get_account(trader);
                    if (account_decrease_inventory(acct, qty) == 0) {
                        BRS_STATUS_INFO status;
                        fill_status_info(trader, &status);
                        trader_send_ack(trader, &status);
                    } else {
                        trader_send_nack(trader);
                    }
                }
            } else if (type == BRS_BUY_PKT) {
                if (payload == NULL || ntohs(hdr.size) < sizeof(BRS_ORDER_INFO)) {
                    debug("[%d] BUY packet with invalid payload", fd);
                    trader_send_nack(trader);
                } else {
                    BRS_ORDER_INFO *info = (BRS_ORDER_INFO *)payload;
                    quantity_t qty = ntohl(info->quantity);
                    funds_t price = ntohl(info->price);
                    orderid_t oid = exchange_post_buy(exchange, trader, qty, price);
                    if (oid != 0) {

                        // broadcast POSTED
                        BRS_PACKET_HEADER pkt;
                        memset(&pkt, 0, sizeof(pkt));
                        pkt.type = BRS_POSTED_PKT;
                        pkt.size = htons(sizeof(BRS_NOTIFY_INFO));
                        struct timespec ts;
                        clock_gettime(CLOCK_REALTIME, &ts);
                        pkt.timestamp_sec = htonl(ts.tv_sec);
                        pkt.timestamp_nsec = htonl(ts.tv_nsec);

                        BRS_NOTIFY_INFO notify_info;
                        notify_info.buyer = htonl(oid);
                        notify_info.seller = htonl(0);

                        notify_info.quantity = htonl(qty);
                        notify_info.price = htonl(price);

                        trader_broadcast_packet(&pkt, &notify_info);

                        // send ACK
                        BRS_STATUS_INFO status;
                        fill_status_info(trader, &status);
                        status.orderid = htonl(oid);
                        trader_send_ack(trader, &status);

                    } else {
                        trader_send_nack(trader);
                    }
                }
            } else if (type == BRS_SELL_PKT) {
                if (payload == NULL || ntohs(hdr.size) < sizeof(BRS_ORDER_INFO)) {
                    debug("[%d] SELL packet with invalid payload", fd);
                    trader_send_nack(trader);
                } else {
                    BRS_ORDER_INFO *info = (BRS_ORDER_INFO *)payload;
                    quantity_t qty = ntohl(info->quantity);
                    funds_t price = ntohl(info->price);
                    orderid_t oid = exchange_post_sell(exchange, trader, qty, price);
                    if (oid != 0) {

                        BRS_PACKET_HEADER pkt;
                        memset(&pkt, 0, sizeof(pkt));
                        pkt.type = BRS_POSTED_PKT;
                        pkt.size = htons(sizeof(BRS_NOTIFY_INFO));
                        struct timespec ts;
                        clock_gettime(CLOCK_REALTIME, &ts);
                        pkt.timestamp_sec = htonl(ts.tv_sec);
                        pkt.timestamp_nsec = htonl(ts.tv_nsec);

                        BRS_NOTIFY_INFO notify_info;
                        notify_info.buyer = htonl(0);
                        notify_info.seller = htonl(oid);

                        notify_info.quantity = htonl(qty);
                        notify_info.price = htonl(price);

                        trader_broadcast_packet(&pkt, &notify_info);

                        // send ACK
                        BRS_STATUS_INFO status;
                        fill_status_info(trader, &status);
                        status.orderid = htonl(oid);
                        trader_send_ack(trader, &status);

                    } else {
                        trader_send_nack(trader);
                    }
                }
            } else if (type == BRS_CANCEL_PKT) {
                if (payload == NULL || ntohs(hdr.size) < sizeof(BRS_CANCEL_INFO)) {
                    debug("[%d] cancel packet with invalid payload", fd);
                    trader_send_nack(trader);
                } else {
                    BRS_CANCEL_INFO *info = (BRS_CANCEL_INFO *)payload;
                    orderid_t oid = ntohl(info->order);
                    quantity_t canceled_qty = 0;
                    if (exchange_cancel(exchange, trader, oid, &canceled_qty) == 0) {
                        BRS_STATUS_INFO status;
                        fill_status_info(trader, &status);
                        status.orderid = htonl(oid);
                        status.quantity = htonl(canceled_qty);
                        trader_send_ack(trader, &status);
                    } else {
                        trader_send_nack(trader);
                    }
                }
            } else {
                trader_send_nack(trader);
            }
        }

        if (payload) {
            free(payload);
            payload = NULL;
        }
    }

    if (logged_in && trader) {
        trader_logout(trader);
        trader_unref(trader, "brs_client_service terminated");
    }

    creg_unregister(client_registry, fd);
    close(fd);
    return NULL;
}