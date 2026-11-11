#include <stdlib.h>
#include <stdio.h>

#include "client_registry.h"
#include "debug.h"
#include "csapp.h"


struct client_registry {
    pthread_mutex_t lock;
    sem_t semaphore;
    int client_count;

    struct client_node {
        int fd;
        struct client_node *next;
    } *clients;
};

// init registry

CLIENT_REGISTRY *creg_init() {
    CLIENT_REGISTRY *cr = malloc(sizeof(CLIENT_REGISTRY));
    if (pthread_mutex_init(&cr->lock, NULL) != 0) {
        free(cr);
        return NULL;
    }

    Sem_init(&cr->semaphore, 0, 0);

    cr->client_count = 0;
    cr->clients = NULL;

    return cr;
}

// fini registry
void creg_fini(CLIENT_REGISTRY *cr) {
    if (cr == NULL) return;

    pthread_mutex_lock(&cr->lock);

    struct client_node *current = cr->clients;
    while (current != NULL) {
        struct client_node *next = current->next;
        free(current);
        current = next;
    }
    pthread_mutex_unlock(&cr->lock);

    pthread_mutex_destroy(&cr->lock);
    sem_destroy(&cr->semaphore);
    free(cr);
}

// register client fd

int creg_register(CLIENT_REGISTRY *cr, int fd) {
    if (cr == NULL) return -1;

    pthread_mutex_lock(&cr->lock);


    struct client_node *nd = malloc(sizeof(struct client_node));
    if (nd == NULL) {
        pthread_mutex_unlock(&cr->lock);
        return -1;
    }
    nd->fd = fd;
    nd->next = cr->clients;
    cr->clients = nd;

    cr->client_count++;
    debug("registered client fd %d (total %d)", fd, cr->client_count);

    pthread_mutex_unlock(&cr->lock);
    return 0;
}

// unregister client fd

int creg_unregister(CLIENT_REGISTRY *cr, int fd) {
    if (cr == NULL) return -1;

    pthread_mutex_lock(&cr->lock);

    struct client_node *prev = NULL;
    struct client_node *curr = cr->clients;

    while (curr != NULL) {
        if (curr->fd == fd) {
            if (prev == NULL) {
                cr->clients = curr->next;
            } else {
                prev->next = curr->next;
            }
            free(curr);
            cr->client_count--;
            debug("Unregistered client fd %d (total %d)", fd, cr->client_count);

            if (cr->client_count == 0) {
                V(&cr->semaphore); //post
            }
            pthread_mutex_unlock(&cr->lock);
            return 0;
        }
        prev = curr;
        curr = curr->next;
    }

    debug("attempted to unregister unknown client fd %d", fd);
    pthread_mutex_unlock(&cr->lock);
    return -1;
}

// wait for empty
void creg_wait_for_empty(CLIENT_REGISTRY *cr) {
    if (cr == NULL) return;

    // wake race??
    pthread_mutex_lock(&cr->lock);
    while (cr->client_count > 0) {
        pthread_mutex_unlock(&cr->lock);
        P(&cr->semaphore); //wait
        pthread_mutex_lock(&cr->lock);
    }
    pthread_mutex_unlock(&cr->lock);
}

// shutdown all
void creg_shutdown_all(CLIENT_REGISTRY *cr) {
    if (cr == NULL) return;

    pthread_mutex_lock(&cr->lock);

    struct client_node *current = cr->clients;
    while (current != NULL) {
        debug("Shutting down client fd %d", current->fd);
        shutdown(current->fd, SHUT_RD);
        current = current->next;
    }

    pthread_mutex_unlock(&cr->lock);
}