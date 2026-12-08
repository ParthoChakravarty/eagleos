#include <eagleos_user.h>

struct fake_tcb {
    uint64_t self;
    uint64_t canary;
    uint64_t tls_errno;
};

static inline uint64_t read_fs_qword(uint64_t offset)
{
    uint64_t val;
    __asm__ volatile ("movq %%fs:(%1), %0" : "=r"(val) : "r"(offset));
    return val;
}

static inline void write_fs_qword(uint64_t offset, uint64_t val)
{
    __asm__ volatile ("movq %0, %%fs:(%1)" : : "r"(val), "r"(offset) : "memory");
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;

    if (argc == 3 && strcmp(argv[1], "--check-cloexec") == 0) {
        bool ok = false;
        int fd = (int)parse_u64_str(argv[2], &ok);
        if (!ok) { return 2; }
        struct eagleos_stat st;
        int rc = sys_fstat(fd, &st);
        return (rc == -EBADF) ? 0 : 1;
    }

    println("Running EagleOS v0.8.1 mlibc ABI self-tests...");
    int failures = 0;

    /* 1. Thread-Local Storage (SYS_TCB_SET / IA32_FS_BASE) across sleep & fork */
    struct fake_tcb tcb;
    tcb.self = (uint64_t)(uintptr_t)&tcb;
    tcb.canary = 0xDEADBEEFCAFEBABEULL;
    tcb.tls_errno = 42ULL;

    bool tls_ok = (sys_tcb_set(&tcb) == 0) &&
                  (read_fs_qword(0) == tcb.self) &&
                  (read_fs_qword(8) == 0xDEADBEEFCAFEBABEULL);
    write_fs_qword(16, 1337ULL);
    (void)sys_sleep_ms(30ULL);
    tls_ok = tls_ok && (read_fs_qword(16) == 1337ULL);

    int fpid = sys_fork();
    if (fpid == 0) {
        bool child_ok = (read_fs_qword(16) == 1337ULL);
        write_fs_qword(16, 9999ULL);
        sys_exit((child_ok && read_fs_qword(16) == 9999ULL) ? 0 : 1);
    } else if (fpid > 0) {
        int fst = -1;
        (void)sys_waitpid(fpid, &fst);
        tls_ok = tls_ok && (fst == 0) && (read_fs_qword(16) == 1337ULL);
    } else {
        tls_ok = false;
    }
    println(tls_ok ? "  [PASS] SYS_TCB_SET (IA32_FS_BASE TLS across sleep & fork)"
                   : "  [FAIL] SYS_TCB_SET (IA32_FS_BASE TLS)");
    if (!tls_ok) { failures++; }

    /* 2. SYS_FSTAT + SYS_FCNTL + O_CLOEXEC across execve() */
    int cfd = sys_open("/etc/hostname", EAGLEOS_O_RDONLY | EAGLEOS_O_CLOEXEC, 0);
    bool fcntl_ok = false;
    if (cfd >= 0) {
        struct eagleos_stat fst;
        int fstat_rc = sys_fstat(cfd, &fst);
        int fdflags = sys_fcntl(cfd, EAGLEOS_F_GETFD, 0);
        int dupfd = sys_fcntl(cfd, EAGLEOS_F_DUPFD, 12U);
        int dupflags = (dupfd >= 0) ? sys_fcntl(dupfd, EAGLEOS_F_GETFD, 0) : -1;

        int ep = sys_fork();
        int est = -1;
        if (ep == 0) {
            char fdstr[16];
            int v = cfd;
            size_t pos = 0;
            if (v >= 10) { fdstr[pos++] = (char)('0' + (v / 10)); }
            fdstr[pos++] = (char)('0' + (v % 10));
            fdstr[pos] = '\0';
            const char *cargv[] = { "/bin/abitest", "--check-cloexec", fdstr, NULL };
            (void)sys_execve("/bin/abitest", cargv);
            sys_exit(99);
        } else if (ep > 0) {
            (void)sys_waitpid(ep, &est);
        }

        fcntl_ok = (fstat_rc == 0) && (fst.st_type == EAGLEOS_TYPE_FILE) &&
                   (fdflags == (int)EAGLEOS_FD_CLOEXEC) &&
                   (dupfd >= 12) && (dupflags == 0) && (est == 0);
        if (dupfd >= 0) { (void)sys_close(dupfd); }
        (void)sys_close(cfd);
    }
    println(fcntl_ok ? "  [PASS] SYS_FSTAT, SYS_FCNTL, and O_CLOEXEC closed on execve()"
                     : "  [FAIL] SYS_FSTAT / SYS_FCNTL / O_CLOEXEC");
    if (!fcntl_ok) { failures++; }

    /* 3. SYS_CLOCK_GETTIME (REALTIME + MONOTONIC) */
    struct eagleos_timespec r1, m1, m2;
    bool clk_ok = (sys_clock_gettime(EAGLEOS_CLOCK_REALTIME, &r1) == 0) &&
                  (sys_clock_gettime(EAGLEOS_CLOCK_MONOTONIC, &m1) == 0);
    (void)sys_sleep_ms(30ULL);
    clk_ok = clk_ok && (sys_clock_gettime(EAGLEOS_CLOCK_MONOTONIC, &m2) == 0);
    int64_t m1_ns = m1.tv_sec * 1000000000LL + m1.tv_nsec;
    int64_t m2_ns = m2.tv_sec * 1000000000LL + m2.tv_nsec;
    clk_ok = clk_ok && (r1.tv_sec >= 1704067200LL) && (m2_ns > m1_ns);
    println(clk_ok ? "  [PASS] SYS_CLOCK_GETTIME (CMOS RTC REALTIME & MONOTONIC)"
                   : "  [FAIL] SYS_CLOCK_GETTIME");
    if (!clk_ok) { failures++; }

    /* 4. SYS_GETDENTS on open directory FD */
    int dfd = sys_open("/bin", EAGLEOS_O_RDONLY | EAGLEOS_O_DIRECTORY, 0);
    bool dent_ok = false;
    if (dfd >= 0) {
        struct eagleos_dirent ents[4];
        int total = 0;
        for (;;) {
            int n = sys_getdents(dfd, ents, 4U);
            if (n <= 0) { break; }
            total += n;
        }
        (void)sys_close(dfd);
        dent_ok = (total >= 12);
    }
    println(dent_ok ? "  [PASS] SYS_GETDENTS streaming open directory FD (/bin)"
                    : "  [FAIL] SYS_GETDENTS");
    if (!dent_ok) { failures++; }

    /* 5. SYS_UNAME, SYS_ACCESS, SYS_GETUID/GID, SYS_ISATTY */
    struct eagleos_utsname u;
    int pfds[2] = { -1, -1 };
    bool misc_ok = (sys_uname(&u) == 0) && (strcmp(u.sysname, "EagleOS") == 0) &&
                   (sys_access("/bin/init", EAGLEOS_F_OK) == 0) &&
                   (sys_access("/no_such_file_xyz", EAGLEOS_F_OK) == -ENOENT) &&
                   (sys_getuid() == 0) && (sys_geteuid() == 0) &&
                   (sys_getgid() == 0) && (sys_getegid() == 0);
    if (sys_pipe(pfds) == 0) {
        misc_ok = misc_ok && (sys_isatty(pfds[0]) == -ENOTTY) && (sys_lseek(pfds[0], 0, EAGLEOS_SEEK_CUR) == -ESPIPE);
        (void)sys_close(pfds[0]);
        (void)sys_close(pfds[1]);
    } else {
        misc_ok = false;
    }
    println(misc_ok ? "  [PASS] SYS_UNAME, SYS_ACCESS, SYS_GETUID/GID, SYS_ISATTY"
                    : "  [FAIL] SYS_UNAME / ACCESS / UID / ISATTY");
    if (!misc_ok) { failures++; }

    /* 6. File-backed SYS_MMAP + SYS_MPROTECT */
    int mfd = sys_open("/etc/hostname", EAGLEOS_O_RDONLY, 0);
    bool mmap_ok = false;
    if (mfd >= 0) {
        char *mapped = (char *)sys_mmap_file(
            NULL, 4096U,
            EAGLEOS_PROT_READ,
            EAGLEOS_MAP_PRIVATE,
            mfd, 0
        );
        (void)sys_close(mfd);
        if (mapped != NULL) {
            bool read_match = (strncmp(mapped, "eagleos", 7U) == 0);
            bool prot_ok = (sys_mprotect(mapped, 4096U, EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE) == 0);
            if (prot_ok) { mapped[0] = 'E'; }
            mmap_ok = read_match && prot_ok && (mapped[0] == 'E') && (sys_munmap(mapped, 4096U) == 0);
        }
    }
    println(mmap_ok ? "  [PASS] File-backed SYS_MMAP + SYS_MPROTECT + SYS_MUNMAP"
                    : "  [FAIL] File-backed SYS_MMAP / SYS_MPROTECT");
    if (!mmap_ok) { failures++; }

    println(failures == 0 ? "All v0.8.1 mlibc ABI tests PASSED!" : "ABI TESTS FAILED!");
    return (failures == 0) ? 0 : 1;
}
