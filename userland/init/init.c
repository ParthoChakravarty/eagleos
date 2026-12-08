#include <eagleos_user.h>

static void show_motd(void)
{
    int fd = sys_open("/etc/motd", EAGLEOS_O_RDONLY, 0);
    if (fd < 0) { return; }
    char buf[128];
    for (;;) {
        int64_t n = sys_read(fd, buf, sizeof(buf));
        if (n <= 0) { break; }
        (void)sys_write(1, buf, (size_t)n);
    }
    (void)sys_close(fd);
}

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    (void)sys_sigaction(SIGINT, SIG_IGN);

    print("\x1b[32m[init]\x1b[0m EagleOS Ring 3 init started (PID ");
    print_i64(sys_getpid());
    print(", exec=");
    print(__eagleos_execfn);
    println(")");
    show_motd();
    println("");

    for (;;) {
        int sh_pid = sys_fork();
        if (sh_pid < 0) {
            print_err("init", "fork", sh_pid);
            return 1;
        }
        if (sh_pid == 0) {
            const char *sh_argv[] = { "/bin/sh", NULL };
            const char *sh_envp[] = {
                "PATH=/bin:/mnt/bin",
                "HOME=/home/user",
                "TERM=ansi",
                "OS=EagleOS",
                NULL
            };
            (void)sys_execve("/bin/sh", sh_argv, sh_envp);
            print_err("init", "/bin/sh", -ENOENT);
            sys_exit(127);
        }

        /* Reap orphaned children until /bin/sh itself exits. */
        for (;;) {
            int status = 0;
            int reaped = sys_waitpid(-1, &status);
            if (reaped == sh_pid) {
                print("\n\x1b[33m[init]\x1b[0m /bin/sh exited (status=");
                print_i64(status);
                println("); respawning...\n");
                break;
            }
            if (reaped < 0) {
                break;
            }
        }
    }
}
