/*
 * EagleOS v0.9.0-9.3 dynamic MAP_SHARED + AF_UNIX + poll() verification app.
 */
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
    printf("=== EagleOS MAP_SHARED + AF_UNIX + poll() Verification ===\n");

    volatile int *shm = (volatile int *)mmap(
        NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0
    );
    if (shm == MAP_FAILED) { perror("mmap MAP_SHARED"); return 1; }
    shm[0] = 111;

    pid_t pid = fork();
    if (pid == 0) {
        if (shm[0] != 111) { _exit(2); }
        shm[0] = 4242;
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0 || shm[0] != 4242) {
        fprintf(stderr, "FAIL: MAP_SHARED value=%d st=%d\n", shm[0], st);
        return 1;
    }
    munmap((void *)(uintptr_t)shm, 4096);
    printf("  [PASS] MAP_SHARED memory visible across fork() (4242)\n");

    const char *sock_path = "/.ipc_test.sock";
    unlink(sock_path);

    int srv = socket(AF_UNIX, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, sock_path);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
    if (listen(srv, 4) != 0) { perror("listen"); return 1; }

    pid_t cpid = fork();
    if (cpid == 0) {
        close(srv);
        int cli = socket(AF_UNIX, SOCK_STREAM, 0);
        if (cli < 0) { _exit(10); }
        if (connect(cli, (struct sockaddr *)&addr, sizeof(addr)) != 0) { _exit(11); }
        const char *req = "HELLO_UNIX";
        if (send(cli, req, strlen(req), 0) != (ssize_t)strlen(req)) { _exit(12); }
        char reply[32] = {0};
        ssize_t n = recv(cli, reply, sizeof(reply) - 1, 0);
        close(cli);
        _exit((n == 9 && strcmp(reply, "ACK_EAGLE") == 0) ? 0 : 13);
    }

    struct pollfd pfd = { .fd = srv, .events = POLLIN, .revents = 0 };
    if (poll(&pfd, 1, 2000) != 1 || !(pfd.revents & POLLIN)) {
        fprintf(stderr, "FAIL: poll(srv) revents=0x%x\n", pfd.revents);
        return 1;
    }

    int conn = accept(srv, NULL, NULL);
    if (conn < 0) { perror("accept"); return 1; }

    pfd.fd = conn;
    pfd.events = POLLIN;
    pfd.revents = 0;
    if (poll(&pfd, 1, 2000) != 1 || !(pfd.revents & POLLIN)) {
        fprintf(stderr, "FAIL: poll(conn) revents=0x%x\n", pfd.revents);
        return 1;
    }

    char buf[32] = {0};
    ssize_t n = recv(conn, buf, sizeof(buf) - 1, 0);
    if (n != 10 || strcmp(buf, "HELLO_UNIX") != 0) {
        fprintf(stderr, "FAIL: recv got '%s' (%zd)\n", buf, n);
        return 1;
    }
    if (send(conn, "ACK_EAGLE", 9, 0) != 9) { perror("send"); return 1; }
    shutdown(conn, SHUT_RDWR);
    close(conn);
    close(srv);
    unlink(sock_path);

    waitpid(cpid, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "FAIL: client exited status=%d\n", st);
        return 1;
    }
    printf("  [PASS] AF_UNIX client/server + poll() roundtrip OK\n");
    printf("=== Shared IPC verification PASSED! ===\n");
    return 0;
}
