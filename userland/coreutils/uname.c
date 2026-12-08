#include <eagleos_user.h>

static void read_hostname(char *out, size_t cap)
{
    strlcpy(out, "eagleos", cap);
    int fd = sys_open("/etc/hostname", EAGLEOS_O_RDONLY, 0);
    if (fd < 0) { return; }
    int64_t n = sys_read(fd, out, cap - 1U);
    (void)sys_close(fd);
    if (n > 0) {
        out[n] = '\0';
        for (size_t i = 0; out[i] != '\0'; i++) {
            if (out[i] == '\n' || out[i] == '\r') { out[i] = '\0'; break; }
        }
    }
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    bool show_s = false, show_n = false, show_r = false, show_m = false;
    if (argc < 2) {
        show_s = true;
    } else {
        for (int i = 1; i < argc; i++) {
            if (argv[i][0] != '-') { continue; }
            for (size_t j = 1U; argv[i][j] != '\0'; j++) {
                switch (argv[i][j]) {
                    case 'a': show_s = show_n = show_r = show_m = true; break;
                    case 's': show_s = true; break;
                    case 'n': show_n = true; break;
                    case 'r': show_r = true; break;
                    case 'm': show_m = true; break;
                    default:
                        write_str_fd(2, "uname: unknown option -"); putc_fd(2, argv[i][j]); putc_fd(2, '\n');
                        return 1;
                }
            }
        }
    }

    char host[64];
    read_hostname(host, sizeof(host));
    bool need_space = false;
    if (show_s) { print("EagleOS"); need_space = true; }
    if (show_n) { if (need_space) { putc_fd(1, ' '); } print(host); need_space = true; }
    if (show_r) { if (need_space) { putc_fd(1, ' '); } print("0.5.0"); need_space = true; }
    if (show_m) { if (need_space) { putc_fd(1, ' '); } print("x86_64"); }
    putc_fd(1, '\n');
    return 0;
}
