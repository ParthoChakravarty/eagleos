#include <eagleos_user.h>

static int dump_fd(int fd, const char *label)
{
    char buf[256];
    for (;;) {
        int64_t n = sys_read(fd, buf, sizeof(buf));
        if (n < 0) { print_err("cat", label, (int)n); return 1; }
        if (n == 0) { break; }
        (void)sys_write(1, buf, (size_t)n);
    }
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    if (argc < 2) {
        return dump_fd(0, "stdin");
    }

    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-") == 0) {
            if (dump_fd(0, "stdin") != 0) { status = 1; }
            continue;
        }
        int fd = sys_open(argv[i], EAGLEOS_O_RDONLY, 0);
        if (fd < 0) { print_err("cat", argv[i], fd); status = 1; continue; }
        if (dump_fd(fd, argv[i]) != 0) { status = 1; }
        (void)sys_close(fd);
    }
    return status;
}
