#include <stdlib.h>
#include <stdio.h>

#include "account.h"
#include "debug.h"
#include "csapp.h"


struct account {
    char *name;
    funds_t balance;
    quantity_t inventory;
    pthread_mutex_t lock;
};

// Global registry
static struct {
    ACCOUNT *accounts[MAX_ACCOUNTS];
    int count;
    pthread_mutex_t lock;
} account_registry;

int accounts_init(void) {
    account_registry.count = 0;
    if (pthread_mutex_init(&account_registry.lock, NULL) != 0) {
        return -1;
    }
    for (int i = 0; i < MAX_ACCOUNTS; i++) {
        account_registry.accounts[i] = NULL;
    }
    return 0;
}


void accounts_fini(void) {
    pthread_mutex_lock(&account_registry.lock);
    for (int i = 0; i < account_registry.count; i++) {
        ACCOUNT *acc = account_registry.accounts[i];
        if (acc) {
            pthread_mutex_destroy(&acc->lock);
            if (acc->name) Free(acc->name);
            Free(acc);
        }
    }
    pthread_mutex_unlock(&account_registry.lock);
    pthread_mutex_destroy(&account_registry.lock);
}


ACCOUNT *account_lookup(char *name) {
    if (name == NULL) return NULL;

    pthread_mutex_lock(&account_registry.lock);

    // Search for existing account
    for (int i = 0; i < account_registry.count; i++) {
        if (strcmp(account_registry.accounts[i]->name, name) == 0) {
            pthread_mutex_unlock(&account_registry.lock);
            return account_registry.accounts[i];
        }
    }

    if (account_registry.count >= MAX_ACCOUNTS) {
        pthread_mutex_unlock(&account_registry.lock);
        return NULL;
    }

    ACCOUNT *new_acc = Malloc(sizeof(ACCOUNT));
    if (new_acc == NULL) {
        pthread_mutex_unlock(&account_registry.lock);
        return NULL;
    }

    new_acc->name = Malloc(strlen(name)+1);
    strcpy(new_acc->name, name);

    if (new_acc->name == NULL) {
        Free(new_acc);
        pthread_mutex_unlock(&account_registry.lock);
        return NULL;
    }

    new_acc->balance = 0;
    new_acc->inventory = 0;
    if (pthread_mutex_init(&new_acc->lock, NULL) != 0) {
        Free(new_acc->name);
        Free(new_acc);
        pthread_mutex_unlock(&account_registry.lock);
        return NULL;
    }

    account_registry.accounts[account_registry.count++] = new_acc;
    
    debug("Created new account for %s", name);

    pthread_mutex_unlock(&account_registry.lock);
    return new_acc;
}


void account_increase_balance(ACCOUNT *account, funds_t amount) {
    if (account == NULL) return;
    pthread_mutex_lock(&account->lock);
    account->balance += amount;
    debug("Account %s balance increased by %d to %d", account->name, amount, account->balance);
    pthread_mutex_unlock(&account->lock);
}


int account_decrease_balance(ACCOUNT *account, funds_t amount) {
    if (account == NULL) return -1;
    int result = -1;
    pthread_mutex_lock(&account->lock);
    if (account->balance >= amount) {
        account->balance -= amount;
        result = 0;
        debug("Account %s balance decreased by %d to %d", account->name, amount, account->balance);
    } else {
        debug("Account %s insufficient funds for decrease of %d (bal: %d)", account->name, amount, account->balance);
    }
    pthread_mutex_unlock(&account->lock);
    return result;
}

void account_increase_inventory(ACCOUNT *account, quantity_t quantity) {
    if (account == NULL) return;
    pthread_mutex_lock(&account->lock);
    account->inventory += quantity;
    debug("Account %s inventory increased by %d to %d", account->name, quantity, account->inventory);
    pthread_mutex_unlock(&account->lock);
}


int account_decrease_inventory(ACCOUNT *account, quantity_t quantity) {
    if (account == NULL) return -1;
    int result = -1;
    pthread_mutex_lock(&account->lock);
    if (account->inventory >= quantity) {
        account->inventory -= quantity;
        result = 0;
        debug("Account %s inventory decreased by %d to %d", account->name, quantity, account->inventory);
    } else {
        debug("Account %s insufficient inventory for decrease of %d (inv: %d)", account->name, quantity, account->inventory);
    }
    pthread_mutex_unlock(&account->lock);
    return result;
}


void account_get_status(ACCOUNT *account, BRS_STATUS_INFO *infop) {
    if (account == NULL || infop == NULL) return;
    pthread_mutex_lock(&account->lock);
    infop->balance = htonl(account->balance);
    infop->inventory = htonl(account->inventory);
    pthread_mutex_unlock(&account->lock);
}

