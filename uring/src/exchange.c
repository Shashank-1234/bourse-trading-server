/*
 * Order book and matching for the io_uring server.
 *
 * Kept deliberately identical to the original exchange.c in data structure
 * and algorithm (unsorted linked lists, full scans for best bid/ask, same
 * price-time priority and trade-price rule), so that before/after numbers
 * isolate the syscall architecture rather than a better book.
 *
 * Differences:
 *   - no matchmaker thread or semaphore: posts set `dirty`, and the event
 *     loop calls exchange_match() once per batch of completions (the same
 *     coalescing the original gets from draining its semaphore);
 *   - no locks (single loop thread);
 *   - fixes: order cost computed in 64 bits and rejected above UINT32_MAX
 *     (the original wrapped and minted funds), and the buyer refund uses the
 *     price saved before the order is freed (the original read freed memory).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "conn.h"
#include "debug.h"
#include "exchange.h"

typedef struct order {
    orderid_t id;
    TRADER *trader;
    quantity_t quantity;
    funds_t price;
    struct order *next;
} ORDER;

struct exchange {
    ORDER *buy_orders, *sell_orders;
    orderid_t next_oid;
    funds_t last_trade_price;
    int dirty;
};

static void add_order(ORDER **list, ORDER *o) {
    o->next = *list;
    *list = o;
}

static int remove_order(ORDER **list, orderid_t id, ORDER **removed) {
    for (ORDER **cur = list; *cur; cur = &(*cur)->next) {
        if ((*cur)->id == id) {
            *removed = *cur;
            *cur = (*cur)->next;
            return 0;
        }
    }
    return -1;
}

EXCHANGE *exchange_init(void) {
    EXCHANGE *x = calloc(1, sizeof *x);
    if (x) x->next_oid = 1;
    return x;
}

static void free_list(ORDER *o) {
    while (o) {
        ORDER *next = o->next;
        trader_unref(o->trader, "exchange fini");
        free(o);
        o = next;
    }
}

void exchange_fini(EXCHANGE *x) {
    if (!x) return;
    free_list(x->buy_orders);
    free_list(x->sell_orders);
    free(x);
}

void exchange_get_status(EXCHANGE *x, ACCOUNT *account, BRS_STATUS_INFO *infop) {
    if (x == NULL || infop == NULL) return;
    funds_t best_buy = 0, min_sell = 0xFFFFFFFF;
    int have_sell = 0;
    for (ORDER *o = x->buy_orders; o; o = o->next)
        if (o->price > best_buy) best_buy = o->price;
    for (ORDER *o = x->sell_orders; o; o = o->next)
        if (o->price < min_sell) { min_sell = o->price; have_sell = 1; }
    infop->bid = htonl(best_buy);
    infop->ask = htonl(have_sell ? min_sell : 0);
    infop->last = htonl(x->last_trade_price);
    if (account) account_get_status(account, infop);
}

static orderid_t post(EXCHANGE *x, ORDER **list, TRADER *t, quantity_t q, funds_t p) {
    ORDER *o = malloc(sizeof *o);
    if (!o) return 0;
    o->id = x->next_oid++;
    o->trader = trader_ref(t, "post");
    o->quantity = q;
    o->price = p;
    add_order(list, o);
    x->dirty = 1;
    return o->id;
}

orderid_t exchange_post_buy(EXCHANGE *x, TRADER *t, quantity_t quantity, funds_t price) {
    if (x == NULL || t == NULL) return 0;
    uint64_t cost = (uint64_t)quantity * price;
    if (cost > UINT32_MAX) return 0;                 /* would wrap funds_t */
    ACCOUNT *acct = trader_get_account(t);
    if (account_decrease_balance(acct, (funds_t)cost) < 0) return 0;
    orderid_t id = post(x, &x->buy_orders, t, quantity, price);
    if (!id) account_increase_balance(acct, (funds_t)cost);
    return id;
}

orderid_t exchange_post_sell(EXCHANGE *x, TRADER *t, quantity_t quantity, funds_t price) {
    if (x == NULL || t == NULL) return 0;
    ACCOUNT *acct = trader_get_account(t);
    if (account_decrease_inventory(acct, quantity) < 0) return 0;
    orderid_t id = post(x, &x->sell_orders, t, quantity, price);
    if (!id) account_increase_inventory(acct, quantity);
    return id;
}

static void notify(uint8_t type, orderid_t buyer, orderid_t seller, quantity_t q, funds_t p,
                   TRADER *to) {
    BRS_PACKET_HEADER pkt;
    BRS_NOTIFY_INFO info = { htonl(buyer), htonl(seller), htonl(q), htonl(p) };
    conn_stamp(&pkt, type, sizeof info);
    if (to) trader_send_packet(to, &pkt, &info);
    else trader_broadcast_packet(&pkt, &info);
}

int exchange_cancel(EXCHANGE *x, TRADER *t, orderid_t order, quantity_t *quantity) {
    if (x == NULL || t == NULL) return -1;
    ORDER *o = NULL;
    int is_buy;
    if (remove_order(&x->buy_orders, order, &o) == 0) {
        is_buy = 1;
        if (o->trader != t) { add_order(&x->buy_orders, o); return -1; }
        account_increase_balance(trader_get_account(t), o->price * o->quantity);
    } else if (remove_order(&x->sell_orders, order, &o) == 0) {
        is_buy = 0;
        if (o->trader != t) { add_order(&x->sell_orders, o); return -1; }
        account_increase_inventory(trader_get_account(t), o->quantity);
    } else {
        return -1;
    }
    *quantity = o->quantity;
    orderid_t id = o->id;
    quantity_t q = o->quantity;
    trader_unref(o->trader, "cancel");
    free(o);
    notify(BRS_CANCELED_PKT, is_buy ? id : 0, is_buy ? 0 : id, q, 0, NULL);
    return 0;
}

int exchange_match(EXCHANGE *x) {
    if (!x || !x->dirty) return 0;
    x->dirty = 0;
    int trades = 0;
    for (;;) {
        ORDER *max_buy = NULL, *min_sell = NULL;
        for (ORDER *b = x->buy_orders; b; b = b->next)
            if (!max_buy || b->price > max_buy->price ||
                (b->price == max_buy->price && b->id < max_buy->id)) max_buy = b;
        for (ORDER *s = x->sell_orders; s; s = s->next)
            if (!min_sell || s->price < min_sell->price ||
                (s->price == min_sell->price && s->id < min_sell->id)) min_sell = s;
        if (!(max_buy && min_sell && max_buy->price >= min_sell->price)) break;

        quantity_t qty = max_buy->quantity < min_sell->quantity ? max_buy->quantity : min_sell->quantity;
        funds_t tp;
        if (x->last_trade_price == 0 || x->last_trade_price < min_sell->price) tp = min_sell->price;
        else if (x->last_trade_price > max_buy->price) tp = max_buy->price;
        else tp = x->last_trade_price;
        x->last_trade_price = tp;

        /* Capture everything needed before either order can be freed. */
        TRADER *bt = trader_ref(max_buy->trader, "trade"), *st = trader_ref(min_sell->trader, "trade");
        orderid_t bid = max_buy->id, sid = min_sell->id;
        funds_t buy_price = max_buy->price;

        max_buy->quantity -= qty;
        min_sell->quantity -= qty;
        ORDER *rm;
        if (max_buy->quantity == 0 && remove_order(&x->buy_orders, bid, &rm) == 0) {
            trader_unref(rm->trader, "buy filled");
            free(rm);
        }
        if (min_sell->quantity == 0 && remove_order(&x->sell_orders, sid, &rm) == 0) {
            trader_unref(rm->trader, "sell filled");
            free(rm);
        }

        account_increase_balance(trader_get_account(st), qty * tp);
        account_increase_inventory(trader_get_account(bt), qty);
        funds_t refund = qty * (buy_price - tp);
        if (refund) account_increase_balance(trader_get_account(bt), refund);

        notify(BRS_BOUGHT_PKT, bid, sid, qty, tp, bt);
        notify(BRS_SOLD_PKT, bid, sid, qty, tp, st);
        notify(BRS_TRADED_PKT, bid, sid, qty, tp, NULL);
        trader_unref(bt, "trade done");
        trader_unref(st, "trade done");
        trades++;
    }
    return trades;
}
