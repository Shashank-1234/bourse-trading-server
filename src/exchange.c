#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include <errno.h>

#include "exchange.h"
#include "server.h"
#include "debug.h"
#include "csapp.h"


typedef struct order {
    orderid_t id;
    TRADER *trader;
    quantity_t quantity;
    funds_t price;
    struct order *next;
} ORDER;


struct exchange {
    pthread_mutex_t lock;
    sem_t match_sem;
    pthread_t match_tid;
    
    ORDER *buy_orders;
    ORDER *sell_orders;
    
    orderid_t next_oid;
    funds_t last_trade_price;
    
    int stop;
};

void *matchmaker(void *arg);

void add_order(ORDER **list, ORDER *new_order) {
    new_order->next = *list;
    *list = new_order;
}

int remove_order(ORDER **list, orderid_t id, ORDER **removed_ptr) {
    ORDER **curr = list;
    while (*curr) {
        if ((*curr)->id == id) {
            *removed_ptr = *curr;
            *curr = (*curr)->next;
            return 0;
        }
        curr = &(*curr)->next;
    }
    return -1;
}

EXCHANGE *exchange_init() {
    EXCHANGE *xchg = malloc(sizeof(EXCHANGE));
    if (xchg == NULL) return NULL;

    if (pthread_mutex_init(&xchg->lock, NULL) != 0) {
        free(xchg);
        return NULL;
    }
    
    Sem_init(&xchg->match_sem, 0, 0);
    
    xchg->buy_orders = NULL;
    xchg->sell_orders = NULL;
    xchg->next_oid = 1;
    xchg->last_trade_price = 0;
    xchg->stop = 0;
    
    // Start matchmaker
    Pthread_create(&xchg->match_tid, NULL, matchmaker, xchg);
    
    return xchg;
}

void exchange_fini(EXCHANGE *xchg) {
    if (xchg == NULL) return;

    pthread_mutex_lock(&xchg->lock);
    xchg->stop = 1;
    pthread_mutex_unlock(&xchg->lock);
    
    // wake/restart
    V(&xchg->match_sem);
    Pthread_join(xchg->match_tid, NULL);

    ORDER *curr = xchg->buy_orders;
    while(curr) {
        ORDER *tmp = curr;
        curr = curr->next;
        if(tmp->trader) trader_unref(tmp->trader, "exchange fini");
        free(tmp);
    }
    curr = xchg->sell_orders;
    while(curr) {
        ORDER *tmp = curr;
        curr = curr->next;
        if(tmp->trader) trader_unref(tmp->trader, "exchange fini");
        free(tmp);
    }

    pthread_mutex_destroy(&xchg->lock);
    sem_destroy(&xchg->match_sem);
    free(xchg);
}

void exchange_get_status(EXCHANGE *xchg, ACCOUNT *account, BRS_STATUS_INFO *infop) {
    if (xchg == NULL || infop == NULL) return;

    pthread_mutex_lock(&xchg->lock);

    funds_t best_buy = 0;
    funds_t best_sell = 0; 
    
    ORDER *curr = xchg->buy_orders;
    while (curr) {
        if (curr->price > best_buy) best_buy = curr->price;
        curr = curr->next;
    }
    
    curr = xchg->sell_orders;
    funds_t min_sell = 0xFFFFFFFF;
    int have_sell = 0;
    while (curr) {
        if (curr->price < min_sell) {
            min_sell = curr->price;
            have_sell = 1;
        }
        curr = curr->next;
    }
    if (!have_sell) min_sell = 0;
    best_sell = min_sell;

    infop->bid = htonl(best_buy);
    infop->ask = htonl(best_sell);
    infop->last = htonl(xchg->last_trade_price);

    pthread_mutex_unlock(&xchg->lock);

    if (account) {
        account_get_status(account, infop);
    }
}

orderid_t exchange_post_buy(EXCHANGE *xchg, TRADER *trader, quantity_t quantity, funds_t price) {
    if (xchg == NULL || trader == NULL) return 0;

    // encumber funds
    ACCOUNT *acct = trader_get_account(trader);
    funds_t cost = (funds_t)quantity * price; 
    if (account_decrease_balance(acct, cost) < 0) {
        debug("Refused buy order: Insufficient funds (Tr: %p, Cost: %d)", trader, cost);
        return 0;
    }

    pthread_mutex_lock(&xchg->lock);
    
    ORDER *ord = malloc(sizeof(ORDER));
    if (ord == NULL) {
        pthread_mutex_unlock(&xchg->lock);
        account_increase_balance(acct, cost);
        return 0;
    }
    ord->id = xchg->next_oid++;
    ord->trader = trader;
    trader_ref(trader, "post buy");
    ord->quantity = quantity;
    ord->price = price;
    
    add_order(&xchg->buy_orders, ord);
    debug("Posted buy order %d: %d @ %d", ord->id, quantity, price);
    
    orderid_t order_id = ord->id;
    
    pthread_mutex_unlock(&xchg->lock);
    
    V(&xchg->match_sem);
    
    return order_id;
}

orderid_t exchange_post_sell(EXCHANGE *xchg, TRADER *trader, quantity_t quantity, funds_t price) {
    if (xchg == NULL || trader == NULL) return 0;

    // encumber inventory
    ACCOUNT *acct = trader_get_account(trader);
    if (account_decrease_inventory(acct, quantity) < 0) {
        debug("Refused sell order: Insufficient inventory (Tr: %p, Qty: %d)", trader, quantity);
        return 0;
    }

    pthread_mutex_lock(&xchg->lock);
    
    ORDER *ord = malloc(sizeof(ORDER));
    if (ord == NULL) {
        pthread_mutex_unlock(&xchg->lock);
        account_increase_inventory(acct, quantity);
        return 0;
    }
    ord->id = xchg->next_oid++;
    ord->trader = trader;
    trader_ref(trader, "post sell");
    ord->quantity = quantity;
    ord->price = price;
    
    add_order(&xchg->sell_orders, ord);
    debug("Posted sell order %d: %d @ %d", ord->id, quantity, price);
    
    orderid_t order_id = ord->id;
    
    pthread_mutex_unlock(&xchg->lock);
    
    // wake matchmaker
    V(&xchg->match_sem);
    
    return order_id;
}

int exchange_cancel(EXCHANGE *xchg, TRADER *trader, orderid_t order, quantity_t *quantity) {
    if (xchg == NULL || trader == NULL) return -1;

    pthread_mutex_lock(&xchg->lock);

    ORDER *ord = NULL;
    int found = 0;
    int is_buy = 0;

    // search buy orders
    if (remove_order(&xchg->buy_orders, order, &ord) == 0) {
        if (ord->trader != trader) {
            add_order(&xchg->buy_orders, ord); 
            pthread_mutex_unlock(&xchg->lock);
            return -1;
        }
        found = 1;
        is_buy = 1;


        // refund
        ACCOUNT *acct = trader_get_account(trader);
        funds_t refund = ord->price * ord->quantity;
        account_increase_balance(acct, refund);
    }
    else if (remove_order(&xchg->sell_orders, order, &ord) == 0) {
        if (ord->trader != trader) {
            add_order(&xchg->sell_orders, ord);
            pthread_mutex_unlock(&xchg->lock);
            return -1;
        }
        found = 1;
        is_buy = 0;
        ACCOUNT *acct = trader_get_account(trader);
        account_increase_inventory(acct, ord->quantity);
    }

    if (!found) {
        pthread_mutex_unlock(&xchg->lock);
        return -1;
    }

    *quantity = ord->quantity;
    orderid_t canceled_order_id = ord->id;
    quantity_t canceled_qty = ord->quantity;

    trader_unref(ord->trader, "cancel");
    free(ord);
    pthread_mutex_unlock(&xchg->lock);

    // Broadcast cancelled
    BRS_PACKET_HEADER pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = BRS_CANCELED_PKT;
    pkt.size = htons(sizeof(BRS_NOTIFY_INFO));
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);
    pkt.timestamp_sec = htonl(ts.tv_sec);
    pkt.timestamp_nsec = htonl(ts.tv_nsec);

    BRS_NOTIFY_INFO info;
    if (is_buy) {
        info.buyer = htonl(canceled_order_id);
        info.seller = htonl(0);
    } else {
        info.buyer = htonl(0);
        info.seller = htonl(canceled_order_id);
    }
    info.quantity = htonl(canceled_qty);
    info.price = htonl(0);

    trader_broadcast_packet(&pkt, &info);
    return 0;
}

void *matchmaker(void *arg) {
    EXCHANGE *xchg = (EXCHANGE *)arg;

    while(1) {
        P(&xchg->match_sem);

        pthread_mutex_lock(&xchg->lock);
        if (xchg->stop) {
            pthread_mutex_unlock(&xchg->lock);
            break;
        }

        int trade_occured = 1;
        while (trade_occured) {
            trade_occured = 0;
            ORDER *best_buy = NULL;
            ORDER *best_sell = NULL;

            ORDER *b = xchg->buy_orders;
            ORDER *max_buy = NULL;
            while(b) {
                if(!max_buy || b->price > max_buy->price) max_buy = b;
                else if(b->price == max_buy->price && b->id < max_buy->id) max_buy = b;
                b = b->next;
            }

            ORDER *s = xchg->sell_orders;
            ORDER *min_sell = NULL;
            while(s) {
                if(!min_sell || s->price < min_sell->price) min_sell = s;
                else if(s->price == min_sell->price && s->id < min_sell->id) min_sell = s;
                s = s->next;
            }

            if (max_buy && min_sell && max_buy->price >= min_sell->price) {
                best_buy = max_buy;
                best_sell = min_sell;

                ACCOUNT *sell_acct = trader_get_account(best_sell->trader);

                quantity_t qty = (best_buy->quantity < best_sell->quantity) ? best_buy->quantity : best_sell->quantity;
                trade_occured = 1;
                debug("Trade executed: Buyer %d, Seller %d", best_buy->id, best_sell->id);

                funds_t trade_price;
                if (xchg->last_trade_price >= min_sell->price && xchg->last_trade_price <= max_buy->price) {
                    trade_price = xchg->last_trade_price;
                } else if (abs((long)xchg->last_trade_price - (long)min_sell->price) < abs((long)xchg->last_trade_price - (long)max_buy->price)) {
                    trade_price = min_sell->price;
                } else {
                    trade_price = max_buy->price;
                }

                if (xchg->last_trade_price < min_sell->price) trade_price = min_sell->price;

                else if (xchg->last_trade_price > max_buy->price) trade_price = max_buy->price;
                else trade_price = xchg->last_trade_price;

                xchg->last_trade_price = trade_price;

                best_buy->quantity -= qty;
                best_sell->quantity -= qty;

                funds_t proceeds = qty * trade_price;
                account_increase_balance(sell_acct, proceeds);

                ACCOUNT *buy_acct = trader_get_account(best_buy->trader);
                account_increase_inventory(buy_acct, qty);

                funds_t refund = qty * (best_buy->price - trade_price);
                if (refund > 0) account_increase_balance(buy_acct, refund);

                // Send packets
                pthread_mutex_unlock(&xchg->lock);

                BRS_PACKET_HEADER pkt;
                memset(&pkt, 0, sizeof(pkt));
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                pkt.timestamp_sec = htonl(ts.tv_sec);
                pkt.timestamp_nsec = htonl(ts.tv_nsec);

                BRS_NOTIFY_INFO notify;
                notify.buyer = htonl(best_buy->id);
                notify.seller = htonl(best_sell->id);
                notify.quantity = htonl(qty);
                notify.price = htonl(trade_price);

                // bought packet
                pkt.type = BRS_BOUGHT_PKT;
                pkt.size = htons(sizeof(BRS_NOTIFY_INFO));
                trader_send_packet(best_buy->trader, &pkt, &notify);

                // sold packet
                pkt.type = BRS_SOLD_PKT;
                pkt.size = htons(sizeof(BRS_NOTIFY_INFO));
                trader_send_packet(best_sell->trader, &pkt, &notify);

                // traded packet 'broadcast'
                pkt.type = BRS_TRADED_PKT;
                pkt.size = htons(sizeof(BRS_NOTIFY_INFO));
                trader_broadcast_packet(&pkt, &notify);

                pthread_mutex_lock(&xchg->lock);

                if (best_buy->quantity == 0) {
                    ORDER *rm;
                    remove_order(&xchg->buy_orders, best_buy->id, &rm);
                    trader_unref(best_buy->trader, "trade complete");
                    free(best_buy);
                }
                if (best_sell->quantity == 0) {
                    ORDER *rm;
                    remove_order(&xchg->sell_orders, best_sell->id, &rm);
                    trader_unref(best_sell->trader, "trade complete");
                    free(best_sell);
                }
            }
        }

        pthread_mutex_unlock(&xchg->lock);
    }
    return NULL;
}
