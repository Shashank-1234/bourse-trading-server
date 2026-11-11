#include <stdlib.h>
#include <getopt.h>

#include "client_registry.h"
#include "exchange.h"
#include "account.h"
#include "trader.h"
#include "debug.h"
#include "csapp.h"
#include "server.h"

extern EXCHANGE *exchange;
extern CLIENT_REGISTRY *client_registry;

static void terminate(int status);

// signal handler
void sighup_handler(int sig){
    debug("Received SIGHUP, terminating");
    terminate(EXIT_SUCCESS);
}

/*
 * "Bourse" exchange server.
 *
 * Usage: bourse <port>
 */

int main(int argc, char* argv[]){
    // Option processing
    int opt;
    char *port_ = NULL;

    while ((opt = getopt(argc, argv, "p:")) != -1){
        switch (opt) {
            case 'p':
                port_ = optarg;
                break;
            default:
                fprintf(stderr, "Usage: %s -p <port>\n", argv[0]);
                exit(EXIT_FAILURE);
        }
    }

   if ((client_registry = creg_init()) == NULL) {
       fprintf(stderr, "Failed to initialize client registry.\n");
       exit(EXIT_FAILURE);
   }
   if (accounts_init() < 0) {
       fprintf(stderr, "Failed to initialize accounts module.\n");
       exit(EXIT_FAILURE);
   }
   if (traders_init() < 0) {
       fprintf(stderr, "Failed to initialize traders module.\n");
       exit(EXIT_FAILURE);
   }
   if ((exchange = exchange_init()) == NULL) {
       fprintf(stderr, "Failed to initialize exchange module.\n");
       exit(EXIT_FAILURE);
   }


   struct sigaction sa_hup, sa_pipe;
   sa_hup.sa_handler = sighup_handler;
   sigemptyset(&sa_hup.sa_mask);
   sa_hup.sa_flags = 0;
   sigaction(SIGHUP, &sa_hup, NULL);

   sa_pipe.sa_handler = SIG_IGN;
   sigemptyset(&sa_pipe.sa_mask);
   sa_pipe.sa_flags = 0;
   sigaction(SIGPIPE, &sa_pipe, NULL);

    int listenfd = Open_listenfd(port_);
    debug("server listening on port %d", atoi(port_));

    while (1) {
        int *connfd_ptr = malloc(sizeof(int));
        if (!connfd_ptr){
            error("Failed to allocate mem for connection");
            continue;
        }

        struct sockaddr_in clientaddr;
        socklen_t clientlen = sizeof(clientaddr);

        *connfd_ptr = Accept(listenfd, (struct sockaddr *) &clientaddr, &clientlen);

        debug("Accepted connection");

        pthread_t tid;
        Pthread_create(&tid, NULL, brs_client_service, connfd_ptr);
    }

    terminate(EXIT_SUCCESS);
}

/*
 * Function called to cleanly shut down the server.
 */
static void terminate(int status) {
    // Shutdown all client connections.
    // This will trigger the eventual termination of service threads.
    creg_shutdown_all(client_registry);

    debug("Waiting for service threads to terminate...");
    creg_wait_for_empty(client_registry);
    debug("All service threads terminated.");

    // Finalize modules.
    creg_fini(client_registry);
    exchange_fini(exchange);
    traders_fini();
    accounts_fini();

    debug("Bourse server terminating");
    exit(status);
}
