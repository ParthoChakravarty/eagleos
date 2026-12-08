/*
 * EagleOS Sample .app Bundle Executable (HelloApp.app)
 * Demonstrates self-contained /mnt/Applications/HelloApp.app packaging & pkg run.
 */
#include <stdio.h>
#include <sys/utsname.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct utsname u;
    if (uname(&u) == 0) {
        printf("Hello from HelloApp.app on %s %s (%s), PID=%d!\n",
               u.sysname, u.release, u.machine, (int)getpid());
    } else {
        printf("Hello from HelloApp.app on EagleOS, PID=%d!\n", (int)getpid());
    }
    if (argc > 1) {
        printf("Args:");
        for (int i = 1; i < argc; i++) { printf(" %s", argv[i]); }
        printf("\n");
    }
    return 0;
}
