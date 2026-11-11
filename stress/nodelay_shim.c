/*
 * Experiment-only LD_PRELOAD shim: sets TCP_NODELAY on every accepted socket.
 *
 * The server sends each response as two write() calls (header, then payload)
 * with Nagle enabled, so the payload waits for the client's delayed ACK
 * (~40 ms on Linux). Running the unmodified binary with and without this shim
 * isolates that effect without changing any server source.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

int accept(int s, struct sockaddr *addr, socklen_t *len) {
    static int (*real_accept)(int, struct sockaddr *, socklen_t *);
    if (!real_accept) real_accept = (int (*)(int, struct sockaddr *, socklen_t *))dlsym(RTLD_NEXT, "accept");
    int fd = real_accept(s, addr, len);
    if (fd >= 0) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    }
    return fd;
}
