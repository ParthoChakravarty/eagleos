/*
 * EagleOS v0.10.0-10.3 Dynamic mlibc AF_INET TCP Verification Suite
 * Tests: bind/listen/accept/connect, >MSS multi-segment stream transfer (6144 B),
 * poll() readiness, getsockname/getpeername, graceful FIN EOF, and ECONNREFUSED.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define STREAM_TEST_LEN 6144U

int main(void)
{
    printf("=== EagleOS AF_INET TCP (SOCK_STREAM) Verification ===\n");

    /* 1. bind(127.0.0.1:0) + listen() + connect() + accept() */
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket srv"); return 1; }

    int one = 1;
    (void)setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in saddr;
    memset(&saddr, 0, sizeof(saddr));
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(0);
    saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(srv, (struct sockaddr *)&saddr, sizeof(saddr)) != 0 || listen(srv, 4) != 0) {
        perror("bind/listen");
        return 1;
    }

    struct sockaddr_in bound;
    socklen_t blen = sizeof(bound);
    if (getsockname(srv, (struct sockaddr *)&bound, &blen) != 0 || ntohs(bound.sin_port) == 0) {
        perror("getsockname");
        return 1;
    }
    uint16_t srv_port = ntohs(bound.sin_port);

    int cli = socket(AF_INET, SOCK_STREAM, 0);
    if (cli < 0) { perror("socket cli"); return 1; }
    (void)setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    if (connect(cli, (struct sockaddr *)&bound, sizeof(bound)) != 0) {
        perror("connect");
        return 1;
    }

    struct pollfd lpfd = { .fd = srv, .events = POLLIN, .revents = 0 };
    if (poll(&lpfd, 1, 200) != 1 || !(lpfd.revents & POLLIN)) {
        fprintf(stderr, "FAIL: listener poll() did not report POLLIN\n");
        return 1;
    }

    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int acc = accept(srv, (struct sockaddr *)&peer, &plen);
    if (acc < 0 || ntohl(peer.sin_addr.s_addr) != INADDR_LOOPBACK || ntohs(peer.sin_port) == 0) {
        perror("accept");
        return 1;
    }

    struct sockaddr_in cpeer;
    socklen_t cplen = sizeof(cpeer);
    if (getpeername(cli, (struct sockaddr *)&cpeer, &cplen) != 0 || ntohs(cpeer.sin_port) != srv_port) {
        perror("getpeername");
        return 1;
    }
    printf("  [PASS] TCP 3-way handshake, poll(LISTEN), accept(:%u <- :%u), getpeername()\n",
           srv_port, ntohs(peer.sin_port));

    /* 2. Multi-segment (>4*MSS) bidirectional stream integrity check */
    uint8_t *tx_buf = (uint8_t *)malloc(STREAM_TEST_LEN);
    uint8_t *rx_buf = (uint8_t *)malloc(STREAM_TEST_LEN);
    if (!tx_buf || !rx_buf) { fprintf(stderr, "OOM\n"); return 1; }
    for (size_t i = 0; i < STREAM_TEST_LEN; i++) {
        tx_buf[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
    }

    size_t sent = 0U;
    while (sent < STREAM_TEST_LEN) {
        ssize_t n = send(cli, tx_buf + sent, STREAM_TEST_LEN - sent, 0);
        if (n <= 0) { perror("send >MSS"); return 1; }
        sent += (size_t)n;
    }

    size_t got = 0U;
    while (got < STREAM_TEST_LEN) {
        struct pollfd rpfd = { .fd = acc, .events = POLLIN, .revents = 0 };
        if (poll(&rpfd, 1, 500) != 1 || !(rpfd.revents & POLLIN)) {
            fprintf(stderr, "FAIL: poll(acc) timed out at %zu/%u bytes\n", got, STREAM_TEST_LEN);
            return 1;
        }
        ssize_t n = recv(acc, rx_buf + got, STREAM_TEST_LEN - got, 0);
        if (n <= 0) { perror("recv >MSS"); return 1; }
        got += (size_t)n;
    }

    if (memcmp(tx_buf, rx_buf, STREAM_TEST_LEN) != 0) {
        fprintf(stderr, "FAIL: multi-segment TCP stream payload mismatch\n");
        return 1;
    }
    printf("  [PASS] Multi-segment TCP stream (%u bytes > 4x MSS) verified byte-for-byte\n",
           STREAM_TEST_LEN);

    /* 3. Reply from server -> client + graceful half-close shutdown(SHUT_WR) -> EOF */
    const char *reply = "TCP_OK_FIN";
    if (send(acc, reply, strlen(reply), 0) != (ssize_t)strlen(reply)) {
        perror("send reply");
        return 1;
    }
    if (shutdown(acc, SHUT_WR) != 0) {
        perror("shutdown SHUT_WR");
        return 1;
    }

    char rbuf[32];
    size_t rpos = 0U;
    for (;;) {
        ssize_t n = recv(cli, rbuf + rpos, sizeof(rbuf) - 1U - rpos, 0);
        if (n < 0) { perror("recv reply/EOF"); return 1; }
        if (n == 0) { break; }
        rpos += (size_t)n;
    }
    rbuf[rpos] = '\0';
    if (strcmp(rbuf, reply) != 0) {
        fprintf(stderr, "FAIL: reply mismatch ('%s' != '%s')\n", rbuf, reply);
        return 1;
    }
    printf("  [PASS] Bidirectional reply + graceful FIN half-close EOF\n");

    free(tx_buf);
    free(rx_buf);
    close(cli);
    close(acc);
    close(srv);

    /* 4. RST -> ECONNREFUSED on closed loopback port */
    int ref = socket(AF_INET, SOCK_STREAM, 0);
    if (ref < 0) { perror("socket ref"); return 1; }
    struct sockaddr_in closed_addr;
    memset(&closed_addr, 0, sizeof(closed_addr));
    closed_addr.sin_family = AF_INET;
    closed_addr.sin_port = htons(1); /* Port 1 is closed */
    closed_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    errno = 0;
    if (connect(ref, (struct sockaddr *)&closed_addr, sizeof(closed_addr)) == 0 ||
        errno != ECONNREFUSED) {
        fprintf(stderr, "FAIL: expected ECONNREFUSED on closed port, got errno=%d\n", errno);
        close(ref);
        return 1;
    }
    close(ref);
    printf("  [PASS] Closed port RST -> ECONNREFUSED\n");

    printf("=== AF_INET TCP verification PASSED! ===\n");
    return 0;
}
