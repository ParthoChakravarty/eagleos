#include <eagleos_user.h>

static char type_char(uint32_t t)
{
    if (t == EAGLEOS_TYPE_DIR) { return 'd'; }
    if (t == EAGLEOS_TYPE_CHARDEV) { return 'c'; }
    if (t == EAGLEOS_TYPE_PIPE) { return 'p'; }
    return '-';
}

static void print_entry_long(const struct eagleos_dirent *ent)
{
    putc_fd(1, type_char(ent->type));
    putc_fd(1, ' ');
    print_octal_mode(ent->mode);
    putc_fd(1, ' ');
    print_u64(ent->size);
    print(ent->type == EAGLEOS_TYPE_DIR ? " B      " : " B      ");
    print(ent->name);
    if (ent->type == EAGLEOS_TYPE_DIR &&
        strcmp(ent->name, ".") != 0 && strcmp(ent->name, "..") != 0) {
        putc_fd(1, '/');
    }
    putc_fd(1, '\n');
}

static bool stdout_is_tty(void)
{
    struct eagleos_termios t;
    return sys_ioctl(1, EAGLEOS_TCGETS, &t) == 0;
}

static int list_path(const char *path, bool show_all, bool long_fmt, bool one_per_line)
{
    struct eagleos_stat st;
    int rc = sys_stat(path, &st);
    if (rc < 0) { print_err("ls", path, rc); return 1; }

    if (st.st_type != EAGLEOS_TYPE_DIR) {
        if (long_fmt) {
            putc_fd(1, type_char(st.st_type)); putc_fd(1, ' ');
            print_octal_mode(st.st_mode); putc_fd(1, ' ');
            print_u64(st.st_size); print(" B  ");
        }
        println(path);
        return 0;
    }

    struct eagleos_dirent ent;
    bool printed_any = false;
    for (size_t idx = 0;; idx++) {
        if (sys_readdir(path, idx, &ent) < 0) { break; }
        if (!show_all && ent.name[0] == '.') { continue; }
        if (long_fmt) {
            print_entry_long(&ent);
        } else {
            if (!one_per_line && printed_any) { print("  "); }
            print(ent.name);
            if (ent.type == EAGLEOS_TYPE_DIR &&
                strcmp(ent.name, ".") != 0 && strcmp(ent.name, "..") != 0) {
                putc_fd(1, '/');
            }
            if (one_per_line) { putc_fd(1, '\n'); }
            printed_any = true;
        }
    }
    if (!long_fmt && !one_per_line && printed_any) { putc_fd(1, '\n'); }
    return 0;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    bool show_all = false;
    bool long_fmt = false;
    bool one_per_line = !stdout_is_tty();
    int path_count = 0;

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            for (size_t j = 1U; argv[i][j] != '\0'; j++) {
                if (argv[i][j] == 'a') { show_all = true; }
                else if (argv[i][j] == 'l') { long_fmt = true; }
                else if (argv[i][j] == '1') { one_per_line = true; }
                else {
                    write_str_fd(2, "ls: unknown option -");
                    putc_fd(2, argv[i][j]); putc_fd(2, '\n');
                    return 1;
                }
            }
        } else {
            path_count++;
        }
    }

    if (path_count == 0) {
        return list_path(".", show_all, long_fmt, one_per_line);
    }

    int status = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') { continue; }
        if (path_count > 1) { print(argv[i]); println(":"); }
        if (list_path(argv[i], show_all, long_fmt, one_per_line) != 0) { status = 1; }
    }
    return status;
}
