#include <eagleos_user.h>

static volatile uint64_t shared_global = 0x1122334455667788ULL;

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    println("Running Ring 3 Unix process self-tests (v0.6.0)...");

    /* 1. brk() / malloc() + mmap() / munmap() */
    char *heap_buf = (char *)malloc(256U);
    if (heap_buf == NULL) { println("  [FAIL] malloc/brk"); return 1; }
    strlcpy(heap_buf, "ParentHeapValue", 256U);

    uint8_t *mm = (uint8_t *)sys_mmap(
        NULL, 8192U,
        EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
        EAGLEOS_MAP_PRIVATE | EAGLEOS_MAP_ANONYMOUS
    );
    if (mm == NULL) { println("  [FAIL] mmap anonymous"); return 1; }
    mm[0] = 0x42U;
    mm[4096] = 0x99U;
    bool mm_ok = (mm[0] == 0x42U && mm[4096] == 0x99U && sys_munmap(mm, 8192U) == 0);
    println(mm_ok ? "  [PASS] brk()/malloc() and anonymous mmap()/munmap()"
                  : "  [FAIL] brk()/malloc() and anonymous mmap()/munmap()");
    if (!mm_ok) { return 1; }

    /* 2. fork() + Copy-on-Write isolation + pipe() IPC + SSE/FXSAVE preservation */
    int pfds[2] = { -1, -1 };
    if (sys_pipe(pfds) < 0) { println("  [FAIL] pipe()"); return 1; }

    volatile double parent_fp = 3.14159265358979;
    volatile uint64_t stack_var = 100ULL;

    int pid = sys_fork();
    if (pid < 0) {
        println("  [FAIL] fork()");
        return 1;
    }

    if (pid == 0) {
        /* Child: mutate global, stack, heap, and SSE register (triggers CoW writes). */
        (void)sys_close(pfds[0]);
        shared_global = 0xCAFEBABE12345678ULL;
        stack_var = 999ULL;
        strlcpy(heap_buf, "ChildCoWValue", 256U);
        volatile double child_fp = parent_fp * 2.0;

        char msg[32];
        if (child_fp > 6.28 && child_fp < 6.29 &&
            strcmp(heap_buf, "ChildCoWValue") == 0 &&
            stack_var == 999ULL &&
            shared_global == 0xCAFEBABE12345678ULL) {
            strlcpy(msg, "CHILD_COW_SSE_OK", sizeof(msg));
        } else {
            strlcpy(msg, "CHILD_BAD", sizeof(msg));
        }
        (void)sys_write(pfds[1], msg, strlen(msg));
        (void)sys_close(pfds[1]);
        sys_exit(42);
    }

    /* Parent: verify pipe message, exit status 42, and untouched CoW pages & SSE state. */
    (void)sys_close(pfds[1]);
    char rbuf[32];
    memset(rbuf, 0, sizeof(rbuf));
    int64_t n = sys_read(pfds[0], rbuf, sizeof(rbuf) - 1U);
    (void)sys_close(pfds[0]);

    int status = 0;
    int reaped = sys_waitpid(pid, &status);

    bool cow_ok = (reaped == pid) && (status == 42) &&
                  (n > 0) && (strcmp(rbuf, "CHILD_COW_SSE_OK") == 0) &&
                  (shared_global == 0x1122334455667788ULL) &&
                  (stack_var == 100ULL) &&
                  (strcmp(heap_buf, "ParentHeapValue") == 0) &&
                  (parent_fp > 3.1415 && parent_fp < 3.1417);

    println(cow_ok ? "  [PASS] fork() + CoW isolation + pipe() + FXSAVE/SSE state"
                   : "  [FAIL] fork() + CoW isolation + pipe() + FXSAVE/SSE state");
    free(heap_buf);
    if (!cow_ok) { return 1; }

    /* 3. POSIX signal delivery: fork a sleeping child and terminate with SIGTERM */
    int sig_child = sys_fork();
    if (sig_child == 0) {
        (void)sys_sleep_ms(10000ULL);
        sys_exit(0);
    }
    (void)sys_sleep_ms(30ULL);
    int krc = sys_kill(sig_child, SIGTERM);
    int sig_status = 0;
    int sig_reaped = sys_waitpid(sig_child, &sig_status);
    bool sig_ok = (krc == 0) && (sig_reaped == sig_child) && (sig_status == 128 + SIGTERM);
    println(sig_ok ? "  [PASS] POSIX kill(SIGTERM) wakes & terminates child (status=143)"
                   : "  [FAIL] POSIX kill(SIGTERM) wakes & terminates child");

    /* 4. TTY winsize ioctl */
    struct eagleos_winsize ws;
    memset(&ws, 0, sizeof(ws));
    bool tty_ok = (sys_ioctl(1, EAGLEOS_TIOCGWINSZ, &ws) == 0) && ws.ws_col >= 40 && ws.ws_row >= 15;
    if (tty_ok) {
        print("  [PASS] TTY TIOCGWINSZ (");
        print_u64(ws.ws_col); print("x"); print_u64(ws.ws_row);
        println(" cells)");
    } else {
        println("  [FAIL] TTY TIOCGWINSZ");
    }

    println((cow_ok && sig_ok && tty_ok) ? "All Ring 3 Unix process tests PASSED!" : "FAILED");
    return (cow_ok && sig_ok && tty_ok) ? 0 : 1;
}
