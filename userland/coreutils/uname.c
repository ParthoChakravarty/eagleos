#include <eagleos_user.h>

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    bool show_s = false, show_n = false, show_r = false, show_m = false;

    if (argc < 2) { show_s = true; }
    else {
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
                        write_str_fd(2, "uname: unknown option -");
                        putc_fd(2, argv[i][j]); putc_fd(2, '\n');
                        return 1;
                }
            }
        }
    }

    struct eagleos_utsname u;
    if (sys_uname(&u) < 0) { return 1; }

    bool sp = false;
    if (show_s) { print(u.sysname); sp = true; }
    if (show_n) { if (sp) { putc_fd(1, ' '); } print(u.nodename); sp = true; }
    if (show_r) { if (sp) { putc_fd(1, ' '); } print(u.release); sp = true; }
    if (show_m) { if (sp) { putc_fd(1, ' '); } print(u.machine); }
    putc_fd(1, '\n');
    return 0;
}
