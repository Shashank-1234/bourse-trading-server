#include <criterion/criterion.h>
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <limits.h>



static void init() {
#ifndef NO_SERVER
    int ret;
    int i = 0;
    do { // Wait for server to start
	ret = system("netstat -an | fgrep '0.0.0.0:9999' > /dev/null");
	sleep(1);
    } while(++i < 30 && WEXITSTATUS(ret));
#endif
}

static void fini() {
}

/*
 * Thread to run a command using system() and collect the exit status.
 */
void *system_thread(void *arg) {
    long ret = system((char *)arg);
    return (void *)ret;
}

// Criterion seems to sort tests by name.  This one can't be delayed
// or others will time out.
Test(student_suite, 00_start_server, .timeout = 30) {
    fprintf(stderr, "server_suite/00_start_server\n");
    int server_pid = 0;
    int ret = system("netstat -an | fgrep '0.0.0.0:9999' > /dev/null");
    cr_assert_neq(WEXITSTATUS(ret), 0, "Server was already running");
    fprintf(stderr, "Starting server...");
    if((server_pid = fork()) == 0) {
	execlp("valgrind", "bourse", "--leak-check=full", "--track-fds=yes",
	       "--error-exitcode=37", "--log-file=valgrind.out", "bin/bourse", "-p", "9999", NULL);
	fprintf(stderr, "Failed to exec server\n");
	abort();
    }
    fprintf(stderr, "pid = %d\n", server_pid);
    char *cmd = "sleep 10";
    pthread_t tid;
    pthread_create(&tid, NULL, system_thread, cmd);
    pthread_join(tid, NULL);
    cr_assert_neq(server_pid, 0, "Server was not started by this test");
    fprintf(stderr, "Sending SIGHUP to server pid %d\n", server_pid);
    kill(server_pid, SIGHUP);
    sleep(5);
    kill(server_pid, SIGKILL);
    wait(&ret);
    fprintf(stderr, "Server wait() returned = 0x%x\n", ret);
    if(WIFSIGNALED(ret)) {
	fprintf(stderr, "Server terminated with signal %d\n", WTERMSIG(ret));	
	system("cat valgrind.out");
	if(WTERMSIG(ret) == 9)
	    cr_assert_fail("Server did not terminate after SIGHUP");
    }
    if(WEXITSTATUS(ret) == 37)
	system("cat valgrind.out");
    cr_assert_neq(WEXITSTATUS(ret), 37, "Valgrind reported errors");
    cr_assert_eq(WEXITSTATUS(ret), 0, "Server exit status was not 0");
}

Test(student_suite, 01_connect, .init = init, .fini = fini, .timeout = 5) {
    fprintf(stderr, "server_suite/01_connect\n");
    int ret = system("util/client -p 9999 </dev/null | grep 'Connected to server'");
    cr_assert_eq(ret, 0, "expected %d, was %d\n", 0, ret);
}


#include "client_registry.h"
// client_registry tests

Test(registry_suite, basic_registry_operations) {
    CLIENT_REGISTRY *cr = creg_init();
    cr_assert_not_null(cr, "Registry initialization failed");

    // Register some clients
    creg_register(cr, 10);
    creg_register(cr, 11);
    creg_register(cr, 12);
    
    // Unregister them
    creg_unregister(cr, 10);
    creg_unregister(cr, 11);
    creg_unregister(cr, 12);
    
    creg_wait_for_empty(cr);
    
    creg_fini(cr);
}

Test(registry_suite, shutdown_all_clients) {
    CLIENT_REGISTRY *cr = creg_init();
    
    creg_register(cr, 100);
    creg_register(cr, 101);
    
    creg_shutdown_all(cr);
    
    // Unregister them
    creg_unregister(cr, 100);
    creg_unregister(cr, 101);
    
    creg_wait_for_empty(cr);
    creg_fini(cr);
}

Test(registry_suite, wait_on_empty_registry) {
    CLIENT_REGISTRY *cr = creg_init();
    
    // empty registry
    creg_wait_for_empty(cr);
    
    creg_fini(cr);
}

#include "protocol.h"

// protocol tests

Test(protocol_suite, zero_payload_packet) {
   int pipefd[2];
   cr_assert_eq(pipe(pipefd), 0, "Failed to create pipe");
  
   BRS_PACKET_HEADER hdr = {0};
   hdr.type = BRS_STATUS_PKT;
   hdr.size = 0;
  
   BRS_PACKET_HEADER net_hdr = hdr;
   net_hdr.size = htons(hdr.size);
   net_hdr.timestamp_sec = htonl(hdr.timestamp_sec);
   net_hdr.timestamp_nsec = htonl(hdr.timestamp_nsec);
  
   write(pipefd[1], &net_hdr, sizeof(BRS_PACKET_HEADER));
  
   BRS_PACKET_HEADER recv_hdr;
   read(pipefd[0], &recv_hdr, sizeof(BRS_PACKET_HEADER));
   recv_hdr.size = ntohs(recv_hdr.size);
  
   cr_assert_eq(recv_hdr.type, BRS_STATUS_PKT, "Type should be STATUS_PKT");
   cr_assert_eq(recv_hdr.size, 0, "Size should be 0 for no payload");
  
   close(pipefd[0]);
   close(pipefd[1]);
}


Test(protocol_suite, large_payload_handling) {
   int pipefd[2];
   cr_assert_eq(pipe(pipefd), 0, "Failed to create pipe");
  
   uint16_t payload_size = 1024;
   char *payload = malloc(payload_size);
   memset(payload, 'A', payload_size);
  
   BRS_PACKET_HEADER hdr = {0};
   hdr.type = BRS_LOGIN_PKT;
   hdr.size = payload_size;
  
   BRS_PACKET_HEADER net_hdr = hdr;
   net_hdr.size = htons(hdr.size);
   net_hdr.timestamp_sec = htonl(hdr.timestamp_sec);
   net_hdr.timestamp_nsec = htonl(hdr.timestamp_nsec);
  
   write(pipefd[1], &net_hdr, sizeof(BRS_PACKET_HEADER));
   write(pipefd[1], payload, payload_size);
  
   BRS_PACKET_HEADER recv_hdr;
   read(pipefd[0], &recv_hdr, sizeof(BRS_PACKET_HEADER));
   recv_hdr.size = ntohs(recv_hdr.size);
  
   char *recv_payload = malloc(recv_hdr.size);
   int total = 0;
   while (total < recv_hdr.size) {
       int n = read(pipefd[0], recv_payload + total, recv_hdr.size - total);
       if (n <= 0) break;
       total += n;
   }
}