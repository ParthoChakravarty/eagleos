/*
 * EagleOS v0.10.0-10.2 Dynamic mlibc AF_INET / UDP / poll() / getaddrinfo() Test
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int main(void)
{
    printf("=== EagleOS AF_INET UDP + poll() + getaddrinfo() Verification ===\n");

    int srv = socket(AF_INET, SOCK_DGRAM, 0);
    int cli = socket(AF_INET, SOCK_DGRAM, 0);
    if (srv < 0 || cli < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_in saddr;
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(0);
    saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(srv, (struct sockaddr *)&saddr, sizeof(saddr)) != 0) {
        perror("bind");
        return 1;
    }

    struct sockaddr_in bound;
    socklen_t blen = sizeof(bound);
    if (getsockname(srv, (struct sockaddr *)&bound, &blen) != 0 || ntohs(bound.sin_port) == 0) {
        perror("getsockname");
        return 1;
    }
    uint16_t srv_port = ntohs(bound.sin_port);

    const char *ping_msg = "EAGLE_UDP_PING";
    if (sendto(cli, ping_msg, strlen(ping_msg), 0, (struct sockaddr *)&bound, sizeof(bound)) != (ssize_t)strlen(ping_msg)) {
        perror("sendto");
        return 1;
    }

    struct pollfd pfd = { .fd = srv, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 200) != 1 || !(pfd.revents & POLLIN)) {
        fprintf(stderr, "FAIL: poll() did not report POLLIN on UDP socket\n");
        return 1;
    }

    char buf[64];
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    ssize_t n = recvfrom(srv, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &flen);
    if (n != (ssize_t)strlen(ping_msg) || memcmp(buf, ping_msg, (size_t)n) != 0) {
        fprintf(stderr, "FAIL: recvfrom payload mismatch\n");
        return 1;
    }
    printf("  [PASS] Loopback UDP bind(:%u), sendto/poll/recvfrom from 127.0.0.1:%u\n",
           srv_port, ntohs(from.sin_port));

    if (connect(cli, (struct sockaddr *)&bound, sizeof(bound)) != 0) {
        perror("connect");
        return 1;
    }
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    if (getpeername(cli, (struct sockaddr *)&peer, &plen) != 0 || ntohs(peer.sin_port) != srv_port) {
        perror("getpeername");
        return 1;
    }
    const char *conn_msg = "CONNECTED_DGRAM";
    if (send(cli, conn_msg, strlen(conn_msg), 0) != (ssize_t)strlen(conn_msg)) {
        perror("send");
        return 1;
    }
    n = recv(srv, buf, sizeof(buf) - 1, 0);
    if (n != (ssize_t)strlen(conn_msg) || memcmp(buf, conn_msg, (size_t)n) != 0) {
        fprintf(stderr, "FAIL: connected UDP send/recv mismatch\n");
        return 1;
    }
    printf("  [PASS] Connected UDP connect()/getpeername()/send()/recv()\n");

    struct timeval tv = { .tv_sec = 0, .tv_usec = 80000 };
    if (setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        perror("setsockopt SO_RCVTIMEO");
        return 1;
    }
    errno = 0;
    n = recv(srv, buf, sizeof(buf), 0);
    if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
        fprintf(stderr, "FAIL: SO_RCVTIMEO expected EAGAIN, got n=%zd errno=%d\n", n, errno);
        return 1;
    }
    int bcast = 1, bcast_out = 0;
    socklen_t optlen = sizeof(bcast_out);
    if (setsockopt(cli, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast)) != 0 ||
        getsockopt(cli, SOL_SOCKET, SO_BROADCAST, &bcast_out, &optlen) != 0 ||
        bcast_out != 1) {
        fprintf(stderr, "FAIL: SO_BROADCAST setsockopt/getsockopt mismatch\n");
        return 1;
    }
    printf("  [PASS] SO_RCVTIMEO (EAGAIN) & SO_BROADCAST setsockopt/getsockopt\n");

    close(cli);
    close(srv);

    if (access("/etc/resolv.conf", R_OK) == 0) {
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        int grc = getaddrinfo("example.com", NULL, &hints, &res);
        if (grc == 0 && res != NULL) {
            struct sockaddr_in *sin = (struct sockaddr_in *)res->ai_addr;
            uint32_t ip = ntohl(sin->sin_addr.s_addr);
            printf("  [PASS] mlibc getaddrinfo(\"example.com\") -> %u.%u.%u.%u\n",
                   (ip >> 24) & 0xFFU, (ip >> 16) & 0xFFU, (ip >> 8) & 0xFFU, ip & 0xFFU);
            freeaddrinfo(res);
        } else {
            printf("  [INFO] getaddrinfo(\"example.com\") skipped/offline (rc=%d)\n", grc);
        }
    }

    printf("=== AF_INET UDP verification PASSED! ===\n");
    return 0;
}
