/*
 * EagleOS v0.9.0 Control CLI for /bin/eagled (/run/eagled.sock).
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define EAGLED_DEFAULT_SOCK "/run/eagled.sock"

static void usage(void)
{
    fprintf(stderr, "Usage: eaglectl [--socket PATH] <status|start|stop|restart|reload|reboot|shutdown|poweroff|halt> [service]\n");
}

int main(int argc, char **argv)
{
    const char *sock_path = EAGLED_DEFAULT_SOCK;
    int argi = 1;
    if (argi + 1 < argc && strcmp(argv[argi], "--socket") == 0) {
        sock_path = argv[argi + 1];
        argi += 2;
    }

    if (argi >= argc) {
        usage();
        return 1;
    }

    char cmd[256];
    if (argi + 1 < argc) {
        snprintf(cmd, sizeof(cmd), "%s %s\n", argv[argi], argv[argi + 1]);
    } else {
        snprintf(cmd, sizeof(cmd), "%s\n", argv[argi]);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("eaglectl: socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("eaglectl: connect");
        close(fd);
        return 1;
    }

    if (send(fd, cmd, strlen(cmd), 0) < 0) {
        perror("eaglectl: send");
        close(fd);
        return 1;
    }

    char buf[512];
    bool saw_err = false;
    bool first_chunk = true;
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) { break; }
        buf[n] = '\0';
        if (first_chunk && strncmp(buf, "ERR ", 4) == 0) { saw_err = true; }
        first_chunk = false;
        fputs(buf, stdout);
    }

    close(fd);
    return saw_err ? 1 : 0;
}
