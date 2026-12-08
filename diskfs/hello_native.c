/*
 * Compile and run natively inside EagleOS v0.9.0 using Tiny C Compiler:
 *   tcc /mnt/hello_native.c -o /mnt/hello_native
 *   /mnt/hello_native
 */
#include <stdio.h>
#include <sys/utsname.h>
#include <unistd.h>

int main(void)
{
    struct utsname u;
    uname(&u);
    printf("Hello from C compiled NATIVELY on %s %s (%s), PID=%d!\n",
           u.sysname, u.release, u.machine, (int)getpid());
    return 0;
}
