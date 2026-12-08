/*
 * EagleOS v0.9.0-9.1A mlibc verification program.
 * Compiled with x86_64-eagleos-gcc against static mlibc (standard C11 + POSIX).
 */
#include <dirent.h>
#include <errno.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    printf("=== Hello from standard C11 + mlibc on EagleOS! ===\n");
    printf("argc=%d, argv[0]=%s, pid=%d, ppid=%d, uid=%u\n",
           argc, argc > 0 ? argv[0] : "(null)", (int)getpid(), (int)getppid(), (unsigned)getuid());

    const char *path_env = getenv("PATH");
    const char *loc = setlocale(LC_ALL, "");
    printf("PATH=%s, locale=%s\n", path_env ? path_env : "(null)", loc ? loc : "(null)");

    struct utsname u;
    if (uname(&u) == 0) {
        printf("uname: %s %s %s (%s)\n", u.sysname, u.nodename, u.release, u.machine);
    }

    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        printf("CLOCK_REALTIME: %lld.%03ld\n", (long long)ts.tv_sec, ts.tv_nsec / 1000000L);
    }

    char *buf = (char *)malloc(128);
    if (buf == NULL) {
        perror("malloc");
        return 1;
    }
    snprintf(buf, 128, "mlibc malloc + snprintf works (errno=%d)", errno);
    printf("heap: %s\n", buf);
    free(buf);

    FILE *fp = fopen("/etc/hostname", "r");
    if (fp != NULL) {
        char host[64] = {0};
        if (fgets(host, sizeof(host), fp) != NULL) {
            printf("fopen(/etc/hostname): %s", host);
        }
        fclose(fp);
    }

    DIR *dir = opendir("/bin");
    if (dir != NULL) {
        int count = 0;
        while (readdir(dir) != NULL) { count++; }
        closedir(dir);
        printf("opendir(/bin): %d entries\n", count);
    }

    pid_t child = fork();
    if (child == 0) {
        printf("child (pid=%d): mlibc fork() OK!\n", (int)getpid());
        _exit(7);
    } else if (child > 0) {
        int status = 0;
        waitpid(child, &status, 0);
        printf("parent: reaped child %d (WEXITSTATUS=%d)\n",
               (int)child, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }

    printf("=== mlibc verification complete! ===\n");
    return 0;
}
