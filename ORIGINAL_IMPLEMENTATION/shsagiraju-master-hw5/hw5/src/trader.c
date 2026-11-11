#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <time.h>

#include "trader.h"
#include "protocol.h"
#include "account.h"
#include "debug.h"
#include "csapp.h"

// Trader structure
struct trader {
    int fd;
    char *name;
    ACCOUNT *account;
    pthread_mutex_t lock;
    int ref_count;
    struct trader *next;
    struct trader *prev;
};


// global registry
static struct {
    TRADER *head;
    pthread_mutex_t lock;
} trader_registry;

int traders_init(void) {
    trader_registry.head = NULL;
    if (pthread_mutex_init(&trader_registry.lock, NULL) != 0) {
        return -1;
    }
    return 0;
}

void traders_fini(void) {
    pthread_mutex_lock(&trader_registry.lock);
    TRADER *curr = trader_registry.head;
    while(curr) {
        TRADER *next = curr->next;

        free(curr->name);
        pthread_mutex_destroy(&curr->lock);
        free(curr);
        curr = next;
    }
    pthread_mutex_unlock(&trader_registry.lock);
    pthread_mutex_destroy(&trader_registry.lock);
}

TRADER *trader_login(int fd, char *name) {
    if (name == NULL) return NULL;

    ACCOUNT *acct = account_lookup(name);
    if (acct == NULL) return NULL;

    TRADER *t = malloc(sizeof(TRADER));
    if (t == NULL) return NULL;

    t->fd = fd;
    t->name = strdup(name);
    if (t->name == NULL) {
        free(t);
        return NULL;
    }
    t->account = acct;
    t->ref_count = 1;

    // recursive mutex
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
   
    if (pthread_mutex_init(&t->lock, &attr) != 0) {
        pthread_mutexattr_destroy(&attr);
        free(t->name);
        free(t);
        return NULL;
    }
    pthread_mutexattr_destroy(&attr);

    pthread_mutex_lock(&trader_registry.lock);
    t->next = trader_registry.head;
    t->prev = NULL;
    if (trader_registry.head) {
        trader_registry.head->prev = t;
    }
    trader_registry.head = t;

    pthread_mutex_unlock(&trader_registry.lock);

    debug("Trader %s logged in (fd %d)", name, fd);
    return t;
}

void trader_logout(TRADER *trader) {
    if (trader == NULL) return;

    debug("Trader %s logging out (fd %d)", trader->name, trader->fd);

    // Remove from global list
    pthread_mutex_lock(&trader_registry.lock);
    if (trader->prev) {
        trader->prev->next = trader->next;
    } else {
        trader_registry.head = trader->next;
    }
    if (trader->next) {
        trader->next->prev = trader->prev;
    }
    trader->next = NULL;
    trader->prev = NULL;
    pthread_mutex_unlock(&trader_registry.lock);

    pthread_mutex_lock(&trader->lock);
    trader->fd = -1; 
    pthread_mutex_unlock(&trader->lock);

    trader_unref(trader, "logout");
}

TRADER *trader_ref(TRADER *trader, char *why) {
    if (trader == NULL) return NULL;
    pthread_mutex_lock(&trader->lock);
    trader->ref_count++;
    debug("Trader %s ref count -> %d (%s)", trader->name, trader->ref_count, why);
    pthread_mutex_unlock(&trader->lock);
    return trader;
}

void trader_unref(TRADER *trader, char *why) {
    if (trader == NULL) return;
    
    pthread_mutex_lock(&trader->lock);
    trader->ref_count--;
    debug("Trader %s ref count -> %d (%s)", trader->name, trader->ref_count, why);
    int zero = (trader->ref_count == 0);
    pthread_mutex_unlock(&trader->lock);

    if (zero) {
        pthread_mutex_destroy(&trader->lock);
        if(trader->name) free(trader->name);
        free(trader);
        debug("Trader freed");
    }
}

ACCOUNT *trader_get_account(TRADER *trader) {
    if (trader == NULL) return NULL;
    return trader->account;
}

int trader_send_packet(TRADER *trader, BRS_PACKET_HEADER *pkt, void *data) {
    if (trader == NULL) return -1;
    
    pthread_mutex_lock(&trader->lock);
    if (trader->fd == -1) {
        pthread_mutex_unlock(&trader->lock);
        return -1;
    }
    
    int ret = proto_send_packet(trader->fd, pkt, data);
    debug("Trader %s sent packet %d to fd %d", trader->name, pkt->type, trader->fd);
    pthread_mutex_unlock(&trader->lock);
    return ret;
}

int trader_broadcast_packet(BRS_PACKET_HEADER *pkt, void *data) {
    pthread_mutex_lock(&trader_registry.lock);
    TRADER *curr = trader_registry.head;
    while (curr) {
        trader_send_packet(curr, pkt, data);
        curr = curr->next;
    }
    pthread_mutex_unlock(&trader_registry.lock);
    return 0;
}

int trader_send_ack(TRADER *trader, BRS_STATUS_INFO *info) {
    BRS_PACKET_HEADER pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = BRS_ACK_PKT;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    pkt.timestamp_sec = htonl(ts.tv_sec);
    pkt.timestamp_nsec = htonl(ts.tv_nsec);
    
    if (info) {
        pkt.size = htons(sizeof(BRS_STATUS_INFO));
        return trader_send_packet(trader, &pkt, info);
    } else {
        pkt.size = htons(0);
        return trader_send_packet(trader, &pkt, NULL);
    }
}

int trader_send_nack(TRADER *trader) {
    BRS_PACKET_HEADER pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = BRS_NACK_PKT;
    pkt.size = htons(0);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    pkt.timestamp_sec = htonl(ts.tv_sec);
    pkt.timestamp_nsec = htonl(ts.tv_nsec);
    
    return trader_send_packet(trader, &pkt, NULL);
}