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

static bool envp_has(char **envp, const char *expected)
{
    if (envp == NULL) { return false; }
    for (size_t i = 0; envp[i] != NULL; i++) {
        if (strcmp(envp[i], expected) == 0) { return true; }
    }
    return false;
}

static bool test_ftruncate_on(const char *path)
{
    int fd = sys_open(path, EAGLEOS_O_RDWR | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
    if (fd < 0) { return false; }

    const char *msg = "ABCDEFGHIJKLMNOP";
    if (sys_write(fd, msg, 16U) != 16) { (void)sys_close(fd); (void)sys_unlink(path); return false; }

    if (sys_ftruncate(fd, 5U) != 0) { (void)sys_close(fd); (void)sys_unlink(path); return false; }
    struct eagleos_stat st;
    if (sys_fstat(fd, &st) != 0 || st.st_size != 5U) {
        (void)sys_close(fd); (void)sys_unlink(path); return false;
    }

    if (sys_ftruncate(fd, 12U) != 0) { (void)sys_close(fd); (void)sys_unlink(path); return false; }
    if (sys_fstat(fd, &st) != 0 || st.st_size != 12U) {
        (void)sys_close(fd); (void)sys_unlink(path); return false;
    }

    char buf[16];
    memset(buf, 0x5A, sizeof(buf));
    if (sys_lseek(fd, 0, EAGLEOS_SEEK_SET) != 0 || sys_read(fd, buf, 16U) != 12) {
        (void)sys_close(fd); (void)sys_unlink(path); return false;
    }

    bool ok = (memcmp(buf, "ABCDE", 5U) == 0);
    for (size_t i = 5U; i < 12U; i++) {
        if (buf[i] != '\0') { ok = false; }
    }

    if (sys_ftruncate(fd, 0U) != 0 || sys_fstat(fd, &st) != 0 || st.st_size != 0U) {
        ok = false;
    }

    (void)sys_close(fd);
    (void)sys_unlink(path);
    return ok;
}

static bool test_rename_on(const char *base_dir)
{
    char p_a[EAGLEOS_PATH_MAX];
    char p_b[EAGLEOS_PATH_MAX];
    char p_d1[EAGLEOS_PATH_MAX];
    char p_d2[EAGLEOS_PATH_MAX];
    char p_sub[EAGLEOS_PATH_MAX];
    char p_sub2[EAGLEOS_PATH_MAX];

    size_t blen = strlen(base_dir);
    bool slash = (blen > 0U && base_dir[blen - 1U] == '/');
    const char *sep = slash ? "" : "/";

    strlcpy(p_a, base_dir, sizeof(p_a)); strlcpy(p_a + strlen(p_a), sep, sizeof(p_a) - strlen(p_a)); strlcpy(p_a + strlen(p_a), ".rn_a", sizeof(p_a) - strlen(p_a));
    strlcpy(p_b, base_dir, sizeof(p_b)); strlcpy(p_b + strlen(p_b), sep, sizeof(p_b) - strlen(p_b)); strlcpy(p_b + strlen(p_b), ".rn_b", sizeof(p_b) - strlen(p_b));
    strlcpy(p_d1, base_dir, sizeof(p_d1)); strlcpy(p_d1 + strlen(p_d1), sep, sizeof(p_d1) - strlen(p_d1)); strlcpy(p_d1 + strlen(p_d1), ".rn_d1", sizeof(p_d1) - strlen(p_d1));
    strlcpy(p_d2, base_dir, sizeof(p_d2)); strlcpy(p_d2 + strlen(p_d2), sep, sizeof(p_d2) - strlen(p_d2)); strlcpy(p_d2 + strlen(p_d2), ".rn_d2", sizeof(p_d2) - strlen(p_d2));
    strlcpy(p_sub, p_d1, sizeof(p_sub)); strlcpy(p_sub + strlen(p_sub), "/item", sizeof(p_sub) - strlen(p_sub));
    strlcpy(p_sub2, p_d2, sizeof(p_sub2)); strlcpy(p_sub2 + strlen(p_sub2), "/item", sizeof(p_sub2) - strlen(p_sub2));

    (void)sys_unlink(p_a); (void)sys_unlink(p_b); (void)sys_unlink(p_sub); (void)sys_unlink(p_sub2);
    (void)sys_rmdir(p_d1); (void)sys_rmdir(p_d2);

    int fa = sys_open(p_a, EAGLEOS_O_RDWR | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
    int fb = sys_open(p_b, EAGLEOS_O_RDWR | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
    if (fa < 0 || fb < 0) {
        if (fa >= 0) { (void)sys_close(fa); }
        if (fb >= 0) { (void)sys_close(fb); }
        return false;
    }
    (void)sys_write(fa, "NEW_DATA", 8U);
    (void)sys_write(fb, "OLD", 3U);
    (void)sys_close(fa);
    (void)sys_close(fb);

    bool ok = (sys_rename(p_a, p_b) == 0) &&
              (sys_access(p_a, EAGLEOS_F_OK) == -ENOENT);

    int fr = sys_open(p_b, EAGLEOS_O_RDONLY, 0);
    if (fr >= 0) {
        char buf[16];
        memset(buf, 0, sizeof(buf));
        int64_t n = sys_read(fr, buf, sizeof(buf));
        (void)sys_close(fr);
        ok = ok && (n == 8) && (memcmp(buf, "NEW_DATA", 8U) == 0);
    } else {
        ok = false;
    }

    if (ok && sys_mkdir(p_d1, 0755U) == 0) {
        int fc = sys_open(p_sub, EAGLEOS_O_RDWR | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
        if (fc >= 0) {
            (void)sys_write(fc, "OK", 2U);
            (void)sys_close(fc);
            ok = (sys_rename(p_d1, p_d2) == 0) &&
                 (sys_access(p_d1, EAGLEOS_F_OK) == -ENOENT) &&
                 (sys_access(p_sub2, EAGLEOS_F_OK) == 0);
        } else {
            ok = false;
        }
    } else {
        ok = false;
    }

    (void)sys_unlink(p_b);
    (void)sys_unlink(p_sub2);
    (void)sys_rmdir(p_d2);
    return ok;
}

int main(int argc, char **argv, char **envp)
{
    if (argc == 3 && strcmp(argv[1], "--check-cloexec") == 0) {
        bool ok = false;
        int fd = (int)parse_u64_str(argv[2], &ok);
        if (!ok) { return 2; }
        struct eagleos_stat st;
        int rc = sys_fstat(fd, &st);
        bool env_ok = envp_has(envp, "EAGLE_ENV_TEST=ok91a");
        return (rc == -EBADF && env_ok) ? 0 : 1;
    }

    println("Running EagleOS v0.9.0-9.1A mlibc ABI self-tests...");
    int failures = 0;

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
            const char *cenvp[] = { "EAGLE_ENV_TEST=ok91a", "PATH=/bin:/mnt/bin", NULL };
            (void)sys_execve("/bin/abitest", cargv, cenvp);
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
    println(fcntl_ok ? "  [PASS] SYS_FSTAT, SYS_FCNTL, O_CLOEXEC & 3-arg SYS_EXECVE envp"
                     : "  [FAIL] SYS_FSTAT / SYS_FCNTL / O_CLOEXEC / EXECVE envp");
    if (!fcntl_ok) { failures++; }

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

    struct eagleos_utsname u;
    int pfds[2] = { -1, -1 };
    bool misc_ok = (sys_uname(&u) == 0) && (strcmp(u.sysname, "EagleOS") == 0) &&
                   (sys_access("/bin/init", EAGLEOS_F_OK) == 0) &&
                   (sys_access("/no_such_file_xyz", EAGLEOS_F_OK) == -ENOENT) &&
                   (sys_getuid() == 0) && (sys_geteuid() == 0) &&
                   (sys_getgid() == 0) && (sys_getegid() == 0);
    if (sys_pipe(pfds) == 0) {
        misc_ok = misc_ok && (sys_isatty(pfds[0]) == -ENOTTY) &&
                  (sys_lseek(pfds[0], 0, EAGLEOS_SEEK_CUR) == -ESPIPE);
        (void)sys_close(pfds[0]);
        (void)sys_close(pfds[1]);
    } else {
        misc_ok = false;
    }
    println(misc_ok ? "  [PASS] SYS_UNAME, SYS_ACCESS, SYS_GETUID/GID, SYS_ISATTY, pipe -ESPIPE"
                    : "  [FAIL] SYS_UNAME / ACCESS / UID / ISATTY / ESPIPE");
    if (!misc_ok) { failures++; }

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

    bool has_mnt = (sys_access("/mnt/welcome_ext2.txt", EAGLEOS_F_OK) == 0);
    bool trunc_ok = test_ftruncate_on("/.abi_trunc");
    if (has_mnt) {
        trunc_ok = trunc_ok && test_ftruncate_on("/mnt/.abi_trunc");
    }
    println(trunc_ok ? "  [PASS] SYS_FTRUNCATE (shrink & zero-fill extend on RAMFS + ext2)"
                     : "  [FAIL] SYS_FTRUNCATE");
    if (!trunc_ok) { failures++; }

    bool ren_ok = test_rename_on("/");
    if (has_mnt) {
        ren_ok = ren_ok && test_rename_on("/mnt");
        int xf = sys_open("/.abi_xdev", EAGLEOS_O_RDWR | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
        if (xf >= 0) {
            (void)sys_close(xf);
            ren_ok = ren_ok && (sys_rename("/.abi_xdev", "/mnt/.abi_xdev") == -EXDEV);
            (void)sys_unlink("/.abi_xdev");
        } else {
            ren_ok = false;
        }
    }
    println(ren_ok ? "  [PASS] SYS_RENAME (file overwrite, dir move, cross-mount -EXDEV)"
                   : "  [FAIL] SYS_RENAME");
    if (!ren_ok) { failures++; }

    println(failures == 0 ? "All v0.9.0-9.1A mlibc ABI tests PASSED!" : "ABI TESTS FAILED!");
    return (failures == 0) ? 0 : 1;
}
