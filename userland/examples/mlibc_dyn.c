/*
 * EagleOS v0.9.0-9.4 dynamic ELF64 PIE + ld.so + $ORIGIN RPATH verification app.
 * Compiled dynamically with x86_64-eagleos-gcc -fPIE -pie against libc.so & libdemo.so.
 */
#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

extern int eagle_demo_compute(int a, int b);
extern const char *eagle_demo_banner(void);

int main(int argc, char **argv)
{
    printf("=== EagleOS Dynamic Linker (ld.so + libc.so + $ORIGIN) Verification ===\n");
    printf("argc=%d, argv[0]=%s, pid=%d, pgid=%d\n",
           argc, argc > 0 ? argv[0] : "(null)", (int)getpid(), (int)getpgid(0));
    printf("PATH=%s, locale=%s\n",
           getenv("PATH") ? getenv("PATH") : "(null)",
           setlocale(LC_ALL, "") ? setlocale(LC_ALL, "") : "(null)");

    struct utsname u;
    if (uname(&u) == 0) {
        printf("uname: %s %s %s (%s)\n", u.sysname, u.nodename, u.release, u.machine);
    }

    int val = eagle_demo_compute(4, 0);
    printf("dso: %s -> compute(4, 0) = %d\n", eagle_demo_banner(), val);
    if (val != 42) {
        fprintf(stderr, "FAIL: expected 42 from libdemo.so, got %d\n", val);
        return 1;
    }

    /* Verify CoW fork() works cleanly across dynamically mapped ld.so + libc.so + libdemo.so */
    pid_t child = fork();
    if (child == 0) {
        int cval = eagle_demo_compute(9, 0);
        printf("child (pid=%d): dynamic fork() OK, compute(9, 0) = %d\n", (int)getpid(), cval);
        _exit(cval == 92 ? 0 : 2);
    } else if (child > 0) {
        int st = 0;
        waitpid(child, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            fprintf(stderr, "FAIL: dynamic child exit status=%d\n", st);
            return 1;
        }
        printf("parent: dynamic child %d exited cleanly (status=0)\n", (int)child);
    } else {
        perror("fork");
        return 1;
    }

    printf("=== Dynamic linking verification PASSED! ===\n");
    return 0;
}
