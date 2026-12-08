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
    print("[init] EagleOS Ring 3 init started (PID ");
    print_i64(sys_getpid());
    print(", exec=");
    print(__eagleos_execfn);
    println(")");

    show_motd();
    println("");

    for (;;) {
        const char *sh_argv[] = { "/bin/sh", NULL };
        int sh_pid = sys_spawn("/bin/sh", sh_argv);
        if (sh_pid < 0) { print_err("init", "/bin/sh", sh_pid); return 1; }
        int status = 0;
        (void)sys_waitpid(sh_pid, &status);
        print("\n[init] /bin/sh exited (status="); print_i64(status); println("); respawning...\n");
    }
}
