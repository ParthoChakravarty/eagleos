#include <eagleos_user.h>

static void count_fd(int fd, uint64_t *lines, uint64_t *words, uint64_t *bytes)
{
    char buf[256];
    bool in_word = false;
    *lines = *words = *bytes = 0;

    for (;;) {
        int64_t n = sys_read(fd, buf, sizeof(buf));
        if (n <= 0) { break; }
        for (int64_t i = 0; i < n; i++) {
            char c = buf[i];
            (*bytes)++;
            if (c == '\n') { (*lines)++; }
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                in_word = false;
            } else if (!in_word) {
                in_word = true;
                (*words)++;
            }
        }
    }
}

static void print_counts(uint64_t l, uint64_t w, uint64_t b,
                         bool show_l, bool show_w, bool show_c, const char *name)
{
    bool sp = false;
    if (show_l) { print_u64(l); sp = true; }
    if (show_w) { if (sp) { print("  "); } print_u64(w); sp = true; }
    if (show_c) { if (sp) { print("  "); } print_u64(b); }
    if (name != NULL) { print("  "); print(name); }
    println("");
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    bool show_l = false, show_w = false, show_c = false;
    int file_count = 0;

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            for (size_t j = 1U; argv[i][j] != '\0'; j++) {
                if (argv[i][j] == 'l') { show_l = true; }
                else if (argv[i][j] == 'w') { show_w = true; }
                else if (argv[i][j] == 'c') { show_c = true; }
                else {
                    write_str_fd(2, "wc: unknown option -");
                    putc_fd(2, argv[i][j]); putc_fd(2, '\n');
                    return 1;
                }
            }
        } else {
            file_count++;
        }
    }

    if (!show_l && !show_w && !show_c) {
        show_l = show_w = show_c = true;
    }

    if (file_count == 0) {
        uint64_t l, w, b;
        count_fd(0, &l, &w, &b);
        print_counts(l, w, b, show_l, show_w, show_c, NULL);
        return 0;
    }

    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') { continue; }
        int fd = sys_open(argv[i], EAGLEOS_O_RDONLY, 0);
        if (fd < 0) { print_err("wc", argv[i], fd); status = 1; continue; }
        uint64_t l, w, b;
        count_fd(fd, &l, &w, &b);
        (void)sys_close(fd);
        print_counts(l, w, b, show_l, show_w, show_c, argv[i]);
    }
    return status;
}
