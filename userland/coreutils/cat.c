#include <eagleos_user.h>

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    if (argc < 2) { write_str_fd(2, "Usage: cat FILE [FILE...]\n"); return 1; }
    int status = 0;
    char buf[256];
    for (int i = 1; i < argc; i++) {
        int fd = sys_open(argv[i], EAGLEOS_O_RDONLY, 0);
        if (fd < 0) { print_err("cat", argv[i], fd); status = 1; continue; }
        bool ended_nl = true;
        for (;;) {
            int64_t n = sys_read(fd, buf, sizeof(buf));
            if (n < 0) { print_err("cat", argv[i], (int)n); status = 1; break; }
            if (n == 0) { break; }
            (void)sys_write(1, buf, (size_t)n);
            ended_nl = (buf[n - 1] == '\n');
        }
        if (!ended_nl) { putc_fd(1, '\n'); }
        (void)sys_close(fd);
    }
    return status;
}
