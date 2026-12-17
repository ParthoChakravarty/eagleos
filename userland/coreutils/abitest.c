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

    println("Running EagleOS v0.22.0 mlibc ABI self-tests...");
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


    /* 9. Native kernel *at() syscalls, mount-crossing, & open-dirfd across rename */
    bool at_ok = false;
    {
        bool ok = true;
        int root_fd = sys_openat(EAGLEOS_AT_FDCWD, "/", EAGLEOS_O_RDONLY | EAGLEOS_O_DIRECTORY, 0);
        if (root_fd < 0) { ok = false; }

        if (ok && has_mnt) {
            /* Downward mount crossing via openat(root_fd, "mnt/welcome_ext2.txt") */
            int wf = sys_openat(root_fd, "mnt/welcome_ext2.txt", EAGLEOS_O_RDONLY, 0);
            ok = (wf >= 0);
            if (wf >= 0) { (void)sys_close(wf); }

            /* Open /mnt via openat & test fstatat + AT_EMPTY_PATH + upward mount crossing ".." */
            int mnt_fd = sys_openat(root_fd, "mnt", EAGLEOS_O_RDONLY | EAGLEOS_O_DIRECTORY, 0);
            if (mnt_fd >= 0) {
                struct eagleos_stat st1, st2;
                ok = ok && (sys_fstatat(mnt_fd, "welcome_ext2.txt", &st1, 0U) == 0) &&
                     (st1.st_type == EAGLEOS_TYPE_FILE) &&
                     (sys_fstatat(mnt_fd, "", &st2, EAGLEOS_AT_EMPTY_PATH) == 0) &&
                     (st2.st_type == EAGLEOS_TYPE_DIR);

                int hf = sys_openat(mnt_fd, "../etc/hostname", EAGLEOS_O_RDONLY, 0);
                if (hf >= 0) {
                    char hbuf[16];
                    memset(hbuf, 0, sizeof(hbuf));
                    int64_t hn = sys_read(hf, hbuf, sizeof(hbuf) - 1U);
                    (void)sys_close(hf);
                    ok = ok && (hn >= 7) && (strncmp(hbuf, "eagleos", 7U) == 0);
                } else {
                    ok = false;
                }
                (void)sys_close(mnt_fd);
            } else {
                ok = false;
            }
        }

        /* Open directory FD survives parent rename (true vnode-relative *at()) */
        if (ok) {
            (void)sys_unlink("/.at_d1/f.txt");
            (void)sys_unlink("/.at_d2/f.txt");
            (void)sys_unlink("/.at_d2/g.txt");
            (void)sys_rmdir("/.at_d1");
            (void)sys_rmdir("/.at_d2");

            ok = (sys_mkdirat(root_fd, ".at_d1", 0755U) == 0);
            int dfd2 = ok ? sys_openat(root_fd, ".at_d1", EAGLEOS_O_RDONLY | EAGLEOS_O_DIRECTORY, 0) : -1;
            if (dfd2 >= 0) {
                int cf = sys_openat(dfd2, "f.txt", EAGLEOS_O_RDWR | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
                if (cf >= 0) {
                    (void)sys_write(cf, "ATOK", 4U);
                    (void)sys_close(cf);
                } else {
                    ok = false;
                }
                ok = ok && (sys_renameat(root_fd, ".at_d1", root_fd, ".at_d2") == 0);
                struct eagleos_stat st;
                ok = ok && (sys_fstatat(dfd2, "f.txt", &st, 0U) == 0) && (st.st_size == 4U);
                ok = ok && (sys_faccessat(dfd2, "f.txt", EAGLEOS_F_OK, 0U) == 0);
                ok = ok && (sys_renameat(dfd2, "f.txt", dfd2, "g.txt") == 0);
                ok = ok && (sys_unlinkat(dfd2, "g.txt", 0U) == 0);
                (void)sys_close(dfd2);
                ok = ok && (sys_unlinkat(root_fd, ".at_d2", EAGLEOS_AT_REMOVEDIR) == 0);
            } else {
                ok = false;
            }
        }
        if (root_fd >= 0) { (void)sys_close(root_fd); }
        at_ok = ok;
    }
    println(at_ok ? "  [PASS] Native kernel *at() (mount-crossing & open-dirfd across rename)"
                  : "  [FAIL] Native kernel *at()");
    if (!at_ok) { failures++; }

    /* 10. Real kernel SYS_SIGPROCMASK (deferred delivery & uncatchable SIGKILL) */
    bool mask_ok = false;
    {
        int mpid = sys_fork();
        if (mpid == 0) {
            uint64_t term_bit = (1ULL << (uint32_t)(SIGTERM - 1));
            uint64_t kill_bit = (1ULL << (uint32_t)(SIGKILL - 1));
            uint64_t req = term_bit | kill_bit;
            uint64_t prev = 0xDEADBEEFULL;
            if (sys_sigprocmask(EAGLEOS_SIG_BLOCK, &req, &prev) != 0) { sys_exit(10); }
            /* Verify SIGKILL was stripped and SIGTERM is masked */
            uint64_t cur_mask = 0;
            if (sys_sigprocmask(EAGLEOS_SIG_SETMASK, NULL, &cur_mask) != 0) { sys_exit(11); }
            if ((cur_mask & term_bit) == 0ULL || (cur_mask & kill_bit) != 0ULL) { sys_exit(12); }

            /* Send SIGTERM to self while blocked — must survive sleep! */
            if (sys_kill(sys_getpid(), SIGTERM) != 0) { sys_exit(13); }
            (void)sys_sleep_ms(20ULL);

            /* Unblocking SIGTERM must immediately deliver the pending signal (exit 128+15=143). */
            (void)sys_sigprocmask(EAGLEOS_SIG_UNBLOCK, &term_bit, NULL);
            sys_exit(14);
        } else if (mpid > 0) {
            int mst = -1;
            (void)sys_waitpid(mpid, &mst);
            mask_ok = (mst == 128 + SIGTERM);
        }
    }
    println(mask_ok ? "  [PASS] SYS_SIGPROCMASK (masked deferral, unblock delivery, SIGKILL immune)"
                    : "  [FAIL] SYS_SIGPROCMASK");
    if (!mask_ok) { failures++; }

    /* 11. Process groups & job control (SYS_SETPGID, SYS_GETPGID, kill(-pgid)) */
    bool pgid_ok = false;
    {
        int pg_pipe[2] = { -1, -1 };
        if (sys_pipe(pg_pipe) == 0) {
            int gpid = sys_fork();
            if (gpid == 0) {
                (void)sys_close(pg_pipe[0]);
                int me = sys_getpid();
                if (sys_setpgid(0, 0) != 0 || sys_getpgid(0) != me) { sys_exit(20); }
                /* Signal parent that pgid is established, then wait to be group-killed. */
                (void)sys_write(pg_pipe[1], "R", 1U);
                (void)sys_close(pg_pipe[1]);
                for (;;) { (void)sys_sleep_ms(500ULL); }
            } else if (gpid > 0) {
                (void)sys_close(pg_pipe[1]);
                char ready = 0;
                int64_t rn = sys_read(pg_pipe[0], &ready, 1U);
                (void)sys_close(pg_pipe[0]);
                int got_pg = sys_getpgid(gpid);
                int krc = (rn == 1 && ready == 'R' && got_pg == gpid)
                              ? sys_kill(-gpid, SIGTERM) : -1;
                int gst = -1;
                (void)sys_waitpid(gpid, &gst);
                pgid_ok = (krc == 0) && (gst == 128 + SIGTERM);
            } else {
                (void)sys_close(pg_pipe[0]);
                (void)sys_close(pg_pipe[1]);
            }
        }
    }
    println(pgid_ok ? "  [PASS] SYS_SETPGID / SYS_GETPGID & process-group kill(-pgid, SIGTERM)"
                    : "  [FAIL] SYS_SETPGID / SYS_GETPGID / kill(-pgid)");
    if (!pgid_ok) { failures++; }


    /* 12. MAP_SHARED anonymous memory + cross-process SYS_FUTEX_WAIT/WAKE + SYS_GETTID */
    bool shm_ok = false;
    {
        volatile int *shm = (volatile int *)sys_mmap(
            NULL, 4096U,
            EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
            EAGLEOS_MAP_SHARED | EAGLEOS_MAP_ANONYMOUS
        );
        if (shm != NULL) {
            shm[0] = 0;
            shm[1] = 0;
            int spid = sys_fork();
            if (spid == 0) {
                (void)sys_sleep_ms(15ULL);
                shm[1] = 0x5A5A;
                __atomic_store_n(&shm[0], 1, __ATOMIC_RELEASE);
                (void)sys_futex_wake(&shm[0], 1);
                sys_exit(0);
            } else if (spid > 0) {
                struct eagleos_timespec ts = { 1, 0 };
                int wrc = sys_futex_wait(&shm[0], 0, &ts);
                int st = -1;
                (void)sys_waitpid(spid, &st);
                shm_ok = (wrc == 0 || wrc == -EAGAIN) &&
                         (shm[0] == 1) && (shm[1] == 0x5A5A) && (st == 0) &&
                         (sys_gettid() == sys_getpid());
            }
            (void)sys_munmap((void *)(uintptr_t)shm, 4096U);
        }
    }
    println(shm_ok ? "  [PASS] MAP_SHARED across fork(), SYS_FUTEX_WAIT/WAKE, & SYS_GETTID"
                   : "  [FAIL] MAP_SHARED / SYS_FUTEX / SYS_GETTID");
    if (!shm_ok) { failures++; }

    /* 13. AF_UNIX SOCK_STREAM (bind/listen/connect/accept/socketpair/shutdown) + SYS_POLL */
    bool sock_ok = false;
    {
        bool ok = true;
        int sp[2] = { -1, -1 };
        if (sys_socketpair(EAGLEOS_AF_UNIX, EAGLEOS_SOCK_STREAM, 0, sp) == 0) {
            struct eagleos_pollfd pfd = { sp[1], EAGLEOS_POLLIN, 0 };
            ok = ok && (sys_poll(&pfd, 1U, 0) == 0);
            ok = ok && (sys_write(sp[0], "PAIR", 4U) == 4);
            ok = ok && (sys_poll(&pfd, 1U, 50) == 1) && ((pfd.revents & EAGLEOS_POLLIN) != 0);
            char pbuf[8];
            memset(pbuf, 0, sizeof(pbuf));
            ok = ok && (sys_read(sp[1], pbuf, sizeof(pbuf)) == 4) && (memcmp(pbuf, "PAIR", 4U) == 0);
            ok = ok && (sys_shutdown(sp[0], EAGLEOS_SHUT_WR) == 0);
            ok = ok && (sys_read(sp[1], pbuf, sizeof(pbuf)) == 0);
            (void)sys_close(sp[0]);
            (void)sys_close(sp[1]);
        } else {
            ok = false;
        }

        (void)sys_unlink("/.abi_sock");
        int srv = sys_socket(EAGLEOS_AF_UNIX, EAGLEOS_SOCK_STREAM, 0);
        if (ok && srv >= 0) {
            struct eagleos_sockaddr_un addr;
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = EAGLEOS_AF_UNIX;
            strlcpy(addr.sun_path, "/.abi_sock", sizeof(addr.sun_path));
            ok = (sys_bind(srv, &addr, sizeof(addr)) == 0) &&
                 (sys_listen(srv, 4) == 0);
            int cli = ok ? sys_socket(EAGLEOS_AF_UNIX, EAGLEOS_SOCK_STREAM, 0) : -1;
            if (ok && cli >= 0) {
                ok = (sys_connect(cli, &addr, sizeof(addr)) == 0);
                struct eagleos_pollfd lpfd = { srv, EAGLEOS_POLLIN, 0 };
                ok = ok && (sys_poll(&lpfd, 1U, 50) == 1) && ((lpfd.revents & EAGLEOS_POLLIN) != 0);
                int acc = ok ? sys_accept(srv, NULL, NULL, 0U) : -1;
                if (ok && acc >= 0) {
                    char msg[16];
                    memset(msg, 0, sizeof(msg));
                    ok = (sys_write(cli, "PING", 4U) == 4) &&
                         (sys_read(acc, msg, sizeof(msg)) == 4) &&
                         (memcmp(msg, "PING", 4U) == 0) &&
                         (sys_write(acc, "PONG", 4U) == 4) &&
                         (sys_read(cli, msg, sizeof(msg)) == 4) &&
                         (memcmp(msg, "PONG", 4U) == 0);
                    (void)sys_close(acc);
                } else {
                    ok = false;
                }
                (void)sys_close(cli);
            } else {
                ok = false;
            }
            (void)sys_close(srv);
            (void)sys_unlink("/.abi_sock");
        } else {
            ok = false;
        }
        sock_ok = ok;
    }
    println(sock_ok ? "  [PASS] AF_UNIX SOCK_STREAM (bind/listen/connect/accept/pair) & SYS_POLL"
                    : "  [FAIL] AF_UNIX / SYS_POLL");
    if (!sock_ok) { failures++; }


    /* 14. Phase 10.1 L2/L3 network syscalls (SYS_NET_INFO + loopback ICMP SYS_NET_PING) */
    bool net_ok = false;
    {
        struct eagleos_ping_req preq;
        memset(&preq, 0, sizeof(preq));
        preq.dst_ip = (127U << 24) | 1U;
        preq.seq = 1U;
        preq.timeout_ms = 1000U;
        int prc = sys_net_ping(&preq);
        bool ping_pass = (prc == 0 && preq.reply_ip == ((127U << 24) | 1U) && preq.reply_bytes == 64U);

        struct eagleos_net_info ninfo;
        int irc = sys_net_info(0U, &ninfo);
        bool info_pass = (irc == -ENODEV) || (irc == 0 && ninfo.mtu == 1500U && ninfo.name[0] != '\0');
        net_ok = ping_pass && info_pass;
    }
    println(net_ok ? "  [PASS] Phase 10.1 L2/L3 net (SYS_NET_INFO & loopback ICMP SYS_NET_PING)"
                   : "  [FAIL] Phase 10.1 L2/L3 net");
    if (!net_ok) { failures++; }


    /* 15. Phase 10.2 AF_INET SOCK_DGRAM syscalls (SYS_SENDTO/RECVFROM/GETSOCKNAME/POLL) */
    bool udp_ok = false;
    {
        int s1 = sys_socket(EAGLEOS_AF_INET, EAGLEOS_SOCK_DGRAM, 0);
        int s2 = sys_socket(EAGLEOS_AF_INET, EAGLEOS_SOCK_DGRAM, 0);
        if (s1 >= 0 && s2 >= 0) {
            struct eagleos_sockaddr_in sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = EAGLEOS_AF_INET;
            sa.sin_port = 0U;
            sa.sin_addr = 0x0100007FU; /* 127.0.0.1 in network byte order */

            bool ok = (sys_bind(s1, &sa, sizeof(sa)) == 0);
            struct eagleos_sockaddr_in bound;
            uint32_t blen = (uint32_t)sizeof(bound);
            ok = ok && (sys_getsockname(s1, &bound, &blen) == 0) && (bound.sin_port != 0U);
            ok = ok && (sys_sendto(s2, "UDP!", 4U, 0U, &bound, sizeof(bound)) == 4);

            struct eagleos_pollfd upfd = { s1, EAGLEOS_POLLIN, 0 };
            ok = ok && (sys_poll(&upfd, 1U, 100) == 1) && ((upfd.revents & EAGLEOS_POLLIN) != 0);

            char rbuf[16];
            memset(rbuf, 0, sizeof(rbuf));
            struct eagleos_sockaddr_in from;
            uint32_t flen = (uint32_t)sizeof(from);
            ok = ok && (sys_recvfrom(s1, rbuf, sizeof(rbuf), 0U, &from, &flen) == 4) &&
                 (memcmp(rbuf, "UDP!", 4U) == 0) && (from.sin_addr == 0x0100007FU);

            udp_ok = ok;
        }
        if (s1 >= 0) { (void)sys_close(s1); }
        if (s2 >= 0) { (void)sys_close(s2); }
    }
    println(udp_ok ? "  [PASS] Phase 10.2 AF_INET UDP (bind/getsockname/sendto/poll/recvfrom)"
                   : "  [FAIL] Phase 10.2 AF_INET UDP");
    if (!udp_ok) { failures++; }


    /* 16. Phase 10.3 AF_INET SOCK_STREAM syscalls (TCP handshake, stream, FIN EOF, RST) */
    bool tcp_ok = false;
    {
        int srv = sys_socket(EAGLEOS_AF_INET, EAGLEOS_SOCK_STREAM, 0);
        int cli = sys_socket(EAGLEOS_AF_INET, EAGLEOS_SOCK_STREAM, 0);
        if (srv >= 0 && cli >= 0) {
            struct eagleos_sockaddr_in sa;
            memset(&sa, 0, sizeof(sa));
            sa.sin_family = EAGLEOS_AF_INET;
            sa.sin_port = 0U;
            sa.sin_addr = 0x0100007FU; /* 127.0.0.1 */

            bool ok = (sys_bind(srv, &sa, sizeof(sa)) == 0) && (sys_listen(srv, 4) == 0);
            struct eagleos_sockaddr_in bound;
            uint32_t blen = (uint32_t)sizeof(bound);
            ok = ok && (sys_getsockname(srv, &bound, &blen) == 0) && (bound.sin_port != 0U);
            ok = ok && (sys_connect(cli, &bound, sizeof(bound)) == 0);

            struct eagleos_pollfd tpfd = { srv, EAGLEOS_POLLIN, 0 };
            ok = ok && (sys_poll(&tpfd, 1U, 100) == 1) && ((tpfd.revents & EAGLEOS_POLLIN) != 0);

            struct eagleos_sockaddr_in peer;
            uint32_t plen = (uint32_t)sizeof(peer);
            int acc = ok ? sys_accept(srv, &peer, &plen, 0U) : -1;
            if (ok && acc >= 0) {
                char msg[16];
                memset(msg, 0, sizeof(msg));
                ok = (sys_write(cli, "TCP!", 4U) == 4) &&
                     (sys_read(acc, msg, sizeof(msg)) == 4) &&
                     (memcmp(msg, "TCP!", 4U) == 0) &&
                     (sys_shutdown(acc, EAGLEOS_SHUT_WR) == 0) &&
                     (sys_read(cli, msg, sizeof(msg)) == 0);
                (void)sys_close(acc);
            } else {
                ok = false;
            }

            int ref = sys_socket(EAGLEOS_AF_INET, EAGLEOS_SOCK_STREAM, 0);
            if (ok && ref >= 0) {
                struct eagleos_sockaddr_in closed_sa;
                memset(&closed_sa, 0, sizeof(closed_sa));
                closed_sa.sin_family = EAGLEOS_AF_INET;
                closed_sa.sin_port = 0x0100U; /* Port 1 network byte order */
                closed_sa.sin_addr = 0x0100007FU;
                ok = (sys_connect(ref, &closed_sa, sizeof(closed_sa)) == -ECONNREFUSED);
                (void)sys_close(ref);
            } else {
                ok = false;
            }
            tcp_ok = ok;
        }
        if (cli >= 0) { (void)sys_close(cli); }
        if (srv >= 0) { (void)sys_close(srv); }
    }
    println(tcp_ok ? "  [PASS] Phase 10.3 AF_INET TCP (handshake/stream/FIN EOF/RST ECONNREFUSED)"
                   : "  [FAIL] Phase 10.3 AF_INET TCP");
    if (!tcp_ok) { failures++; }


    /* 17. Phase 11.1 /dev/fb0 & /dev/input (FBIOGET_INFO, VRAM mmap+fork, mouse/kbd poll) */
    bool gfx_ok = false;
    {
        int fb = sys_open("/dev/fb0", EAGLEOS_O_RDWR, 0U);
        int mf = sys_open("/dev/input/mouse0", EAGLEOS_O_RDONLY | EAGLEOS_O_NONBLOCK, 0U);
        int kf = sys_open("/dev/input/kbd0", EAGLEOS_O_RDONLY | EAGLEOS_O_NONBLOCK, 0U);
        if (fb >= 0 && mf >= 0 && kf >= 0) {
            struct eagleos_fb_info fi;
            memset(&fi, 0, sizeof(fi));
            bool ok = (sys_ioctl(fb, EAGLEOS_FBIOGET_INFO, &fi) == 0) &&
                      (fi.width > 0U) && (fi.height > 0U) &&
                      (fi.bpp == 32U) && (fi.pitch >= fi.width * 4U) &&
                      (fi.size >= fi.pitch * fi.height);

            /* Verify /dev/fb0 VRAM mmap + fork() safety (VMM_FLAG_DEVICE) */
            void *vm = ok ? sys_mmap_file(NULL, 4096U,
                                          EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                                          EAGLEOS_MAP_SHARED, fb, 0)
                          : NULL;
            ok = ok && (vm != NULL);
            if (ok) {
                int cpid = sys_fork();
                if (cpid == 0) {
                    volatile uint32_t *p = (volatile uint32_t *)vm;
                    uint32_t sample = p[0];
                    (void)sample;
                    sys_exit(0);
                } else if (cpid > 0) {
                    int st = -1;
                    ok = (sys_waitpid(cpid, &st) == cpid) && (st == 0);
                } else {
                    ok = false;
                }
                ok = ok && (sys_munmap(vm, 4096U) == 0);
            }

            /* Verify non-spinning poll() & O_NONBLOCK read on /dev/input/mouse0 + kbd0 */
            struct eagleos_pollfd ipfds[2] = {
                { mf, EAGLEOS_POLLIN, 0 },
                { kf, EAGLEOS_POLLIN, 0 }
            };
            ok = ok && (sys_poll(ipfds, 2U, 10) >= 0);

            struct eagleos_mouse_event mev;
            int64_t mr = sys_read(mf, &mev, sizeof(mev));
            ok = ok && (mr == -EAGAIN || mr == (int64_t)sizeof(mev));

            gfx_ok = ok;
        }
        if (kf >= 0) { (void)sys_close(kf); }
        if (mf >= 0) { (void)sys_close(mf); }
        if (fb >= 0) { (void)sys_close(fb); }
    }
    println(gfx_ok ? "  [PASS] Phase 11.1 /dev/fb0 & /dev/input (FBIOGET_INFO, VRAM mmap+fork, poll)"
                   : "  [FAIL] Phase 11.1 /dev/fb0 & /dev/input");
    if (!gfx_ok) { failures++; }


    /* 18. Phase 11.2 /dev/shm cross-process zero-copy MAP_SHARED */
    bool devshm_ok = false;
    {
        const char *sp = "/dev/shm/abitest_shm";
        (void)sys_unlink(sp);
        int sfd = sys_open(sp, EAGLEOS_O_CREAT | EAGLEOS_O_RDWR | EAGLEOS_O_TRUNC, 0666U);
        if (sfd >= 0) {
            bool ok = (sys_ftruncate(sfd, 4096U) == 0);
            volatile uint32_t *pmap = ok ? (volatile uint32_t *)sys_mmap_file(
                NULL, 4096U, EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                EAGLEOS_MAP_SHARED, sfd, 0) : NULL;
            ok = ok && (pmap != NULL);
            if (ok) {
                pmap[0] = 0x11112222U;
                int cpid = sys_fork();
                if (cpid == 0) {
                    /* Child opens the same /dev/shm path INDEPENDENTLY and maps it fresh */
                    int shm_cfd = sys_open(sp, EAGLEOS_O_RDWR, 0U);
                    if (shm_cfd < 0) { sys_exit(2); }
                    volatile uint32_t *cmap = (volatile uint32_t *)sys_mmap_file(
                        NULL, 4096U, EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                        EAGLEOS_MAP_SHARED, shm_cfd, 0);
                    if (cmap == NULL || cmap[0] != 0x11112222U) { sys_exit(3); }
                    cmap[0] = 0xEA61E112U;
                    cmap[1] = 0xCAFEBABEU;
                    (void)sys_munmap((void *)cmap, 4096U);
                    (void)sys_close(shm_cfd);
                    sys_exit(0);
                } else if (cpid > 0) {
                    int st = -1;
                    ok = (sys_waitpid(cpid, &st) == cpid) && (st == 0) &&
                         (pmap[0] == 0xEA61E112U) && (pmap[1] == 0xCAFEBABEU);
                } else {
                    ok = false;
                }
                ok = ok && (sys_munmap((void *)pmap, 4096U) == 0);
            }
            (void)sys_close(sfd);
            (void)sys_unlink(sp);
            devshm_ok = ok;
        }
    }
    println(devshm_ok ? "  [PASS] Phase 11.2 /dev/shm cross-process zero-copy MAP_SHARED"
                   : "  [FAIL] Phase 11.2 /dev/shm cross-process MAP_SHARED");
    if (!devshm_ok) { failures++; }

    /* 19. Phase 18.0 Unix98 PTY (/dev/ptmx + /dev/pts/N + TIOCSWINSZ + raw/canon) */
    bool pty_ok = false;
    {
        int pty_mfd = sys_open("/dev/ptmx", EAGLEOS_O_RDWR | EAGLEOS_O_NONBLOCK, 0U);
        if (pty_mfd >= 0) {
            uint32_t ptn = 99U;
            int unlock = 0;
            bool ok = (sys_ioctl(pty_mfd, EAGLEOS_TIOCGPTN, &ptn) == 0) && (ptn < 8U) &&
                      (sys_ioctl(pty_mfd, EAGLEOS_TIOCSPTLCK, &unlock) == 0);
            char spath[32];
            strlcpy(spath, "/dev/pts/0", sizeof(spath));
            spath[9] = (char)('0' + (char)ptn);

            int pty_sfd = ok ? sys_open(spath, EAGLEOS_O_RDWR | EAGLEOS_O_NONBLOCK, 0U) : -1;
            ok = ok && (pty_sfd >= 0) && (sys_isatty(pty_sfd) == 0) &&
                 (sys_lseek(pty_sfd, 0, EAGLEOS_SEEK_CUR) == -ESPIPE);

            struct eagleos_winsize wset = { 30U, 100U, 0U, 0U };
            struct eagleos_winsize wget;
            memset(&wget, 0, sizeof(wget));
            ok = ok && (sys_ioctl(pty_mfd, EAGLEOS_TIOCSWINSZ, &wset) == 0) &&
                 (sys_ioctl(pty_sfd, EAGLEOS_TIOCGWINSZ, &wget) == 0) &&
                 (wget.ws_row == 30U) && (wget.ws_col == 100U);

            if (ok) {
                char msg[4] = { 'h', 'i', '\n', '\0' };
                ok = (sys_write(pty_mfd, msg, 3U) == 3);
                char sbuf[16];
                memset(sbuf, 0, sizeof(sbuf));
                int64_t sr = sys_read(pty_sfd, sbuf, sizeof(sbuf));
                ok = ok && (sr == 3) && (memcmp(sbuf, "hi\n", 3U) == 0);

                char mbuf[16];
                memset(mbuf, 0, sizeof(mbuf));
                int64_t mr = sys_read(pty_mfd, mbuf, sizeof(mbuf));
                ok = ok && (mr >= 3);
            }

            if (ok) {
                struct eagleos_termios ti;
                memset(&ti, 0, sizeof(ti));
                ti.c_cc_vtime_vmin = EAGLEOS_TERMIOS_EXT | 1U;
                ok = (sys_ioctl(pty_sfd, EAGLEOS_TCSETS, &ti) == 0);
                char ch = 'Z';
                ok = ok && (sys_write(pty_mfd, &ch, 1U) == 1);
                char outc = 0;
                ok = ok && (sys_read(pty_sfd, &outc, 1U) == 1) && (outc == 'Z');
            }

            if (pty_sfd >= 0) { (void)sys_close(pty_sfd); }
            (void)sys_close(pty_mfd);
            pty_ok = ok;
        }
    }
    println(pty_ok ? "  [PASS] Phase 18.0 Unix98 PTY (/dev/ptmx, /dev/pts/N, isatty, TIOCSWINSZ, raw/canon)"
                   : "  [FAIL] Phase 18.0 Unix98 PTY");
    if (!pty_ok) { failures++; }

    /* 20. Phase 18.0 /proc virtual filesystem */
    bool proc_ok = false;
    {
        bool ok = true;
        char pbuf[256];
        int pr_fd = sys_open("/proc/version", EAGLEOS_O_RDONLY, 0U);
        memset(pbuf, 0, sizeof(pbuf));
        ok = ok && (pr_fd >= 0) && (sys_read(pr_fd, pbuf, sizeof(pbuf) - 1U) > 8) &&
             (strncmp(pbuf, "EagleOS", 7U) == 0);
        if (pr_fd >= 0) { (void)sys_close(pr_fd); }

        pr_fd = sys_open("/proc/meminfo", EAGLEOS_O_RDONLY, 0U);
        memset(pbuf, 0, sizeof(pbuf));
        ok = ok && (pr_fd >= 0) && (sys_read(pr_fd, pbuf, sizeof(pbuf) - 1U) > 16) &&
             (strncmp(pbuf, "MemTotal:", 9U) == 0);
        if (pr_fd >= 0) { (void)sys_close(pr_fd); }

        pr_fd = sys_open("/proc/self/status", EAGLEOS_O_RDONLY, 0U);
        memset(pbuf, 0, sizeof(pbuf));
        ok = ok && (pr_fd >= 0) && (sys_read(pr_fd, pbuf, sizeof(pbuf) - 1U) > 16) &&
             (strncmp(pbuf, "Name:", 5U) == 0);
        if (pr_fd >= 0) { (void)sys_close(pr_fd); }

        pr_fd = sys_open("/proc/cpuinfo", EAGLEOS_O_RDONLY, 0U);
        memset(pbuf, 0, sizeof(pbuf));
        ok = ok && (pr_fd >= 0) && (sys_read(pr_fd, pbuf, sizeof(pbuf) - 1U) > 16);
        if (pr_fd >= 0) { (void)sys_close(pr_fd); }

        struct eagleos_dirent pde;
        ok = ok && (sys_readdir("/proc", 2U, &pde) == 0);
        proc_ok = ok;
    }
    println(proc_ok ? "  [PASS] Phase 18.0 /proc virtual filesystem (version, meminfo, cpuinfo, self/status)"
                    : "  [FAIL] Phase 18.0 /proc virtual filesystem");
    if (!proc_ok) { failures++; }

    /* 21. Phase 19.1 SMP /proc/stat & TLB shootdown stress (mmap -> mprotect -> munmap) */
    bool smp_ok = false;
    {
        bool ok = true;
        for (int iter = 0; iter < 8 && ok; iter++) {
            void *pg = sys_mmap(NULL, 16384U, EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                                EAGLEOS_MAP_PRIVATE | EAGLEOS_MAP_ANONYMOUS);
            if (pg == NULL) { ok = false; break; }
            volatile uint32_t *p32 = (volatile uint32_t *)pg;
            p32[0] = 0x19190000U + (uint32_t)iter;
            p32[2048] = 0xA5A50000U + (uint32_t)iter;
            ok = ok && (sys_mprotect(pg, 16384U, EAGLEOS_PROT_READ) == 0);
            ok = ok && (p32[0] == 0x19190000U + (uint32_t)iter);
            ok = ok && (sys_munmap(pg, 16384U) == 0);
        }

        char sbuf[512];
        memset(sbuf, 0, sizeof(sbuf));
        int sfd = sys_open("/proc/stat", EAGLEOS_O_RDONLY, 0U);
        int64_t sr = (sfd >= 0) ? sys_read(sfd, sbuf, sizeof(sbuf) - 1U) : -1;
        if (sfd >= 0) { (void)sys_close(sfd); }
        bool has_cpus = false;
        if (sr > 16) {
            for (int64_t k = 0; k + 11 <= sr; k++) {
                if (memcmp(sbuf + k, "cpus_online", 11U) == 0) { has_cpus = true; break; }
            }
        }
        smp_ok = ok && has_cpus;
    }
    println(smp_ok ? "  [PASS] Phase 19.1 SMP /proc/stat & IPI TLB shootdown stress (mmap/mprotect/munmap)"
                   : "  [FAIL] Phase 19.1 SMP /proc/stat & IPI TLB shootdown stress");
    if (!smp_ok) { failures++; }

    /* 22. Phase 19.2 Parallel SMP Multi-Core Stress (4 forked workers + shared atomics + mmap/CoW) */
    bool smp_par_ok = false;
    {
        volatile uint32_t *sh = (volatile uint32_t *)sys_mmap(
            NULL, 4096U, EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
            EAGLEOS_MAP_SHARED | EAGLEOS_MAP_ANONYMOUS);
        if (sh != NULL) {
            sh[0] = 0U; /* atomic counter incremented by all 4 workers */
            sh[1] = 0U; /* done workers */
            int wpids[4] = { -1, -1, -1, -1 };
            bool spawned = true;
            for (int w = 0; w < 4; w++) {
                int cpid = sys_fork();
                if (cpid == 0) {
                    /* Each worker exercises private CoW/mmap/mprotect + shared atomic contention */
                    void *priv = sys_mmap(NULL, 8192U, EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                                          EAGLEOS_MAP_PRIVATE | EAGLEOS_MAP_ANONYMOUS);
                    if (priv == NULL) { sys_exit(2); }
                    volatile uint32_t *pp = (volatile uint32_t *)priv;
                    for (uint32_t k = 0U; k < 2500U; k++) {
                        pp[k & 511U] = k ^ (uint32_t)(w * 31);
                        __atomic_add_fetch(&sh[0], 1U, __ATOMIC_RELAXED);
                    }
                    if (sys_mprotect(priv, 8192U, EAGLEOS_PROT_READ) != 0) { sys_exit(3); }
                    if (sys_munmap(priv, 8192U) != 0) { sys_exit(4); }
                    __atomic_add_fetch(&sh[1], 1U, __ATOMIC_ACQ_REL);
                    sys_exit(0);
                } else if (cpid > 0) {
                    wpids[w] = cpid;
                } else {
                    spawned = false;
                    break;
                }
            }
            bool all_zero = spawned;
            for (int w = 0; w < 4; w++) {
                if (wpids[w] > 0) {
                    int wst = -1;
                    if (sys_waitpid(wpids[w], &wst) != wpids[w] || wst != 0) {
                        all_zero = false;
                    }
                }
            }
            smp_par_ok = all_zero && (sh[0] == 10000U) && (sh[1] == 4U);
            (void)sys_munmap((void *)sh, 4096U);
        }
    }
    println(smp_par_ok ? "  [PASS] Phase 19.2 Parallel SMP stress (4 concurrent workers, 10000 atomics, CoW/mmap)"
                       : "  [FAIL] Phase 19.2 Parallel SMP stress");
    if (!smp_par_ok) { failures++; }

    /* 23. Phase 20.2 Kernel CSPRNG (/dev/urandom + SYS_GETRANDOM) & SYS_CLOCK_SETTIME */
    bool crypto_ok = false;
    {
        bool ok = true;
        uint8_t ur1[32], ur2[32], gr1[64], gr2[64];
        memset(ur1, 0, sizeof(ur1)); memset(ur2, 0, sizeof(ur2));
        memset(gr1, 0, sizeof(gr1)); memset(gr2, 0, sizeof(gr2));

        int ufd = sys_open("/dev/urandom", EAGLEOS_O_RDONLY, 0U);
        ok = ok && (ufd >= 0) &&
             (sys_read(ufd, ur1, sizeof(ur1)) == (int64_t)sizeof(ur1)) &&
             (sys_read(ufd, ur2, sizeof(ur2)) == (int64_t)sizeof(ur2)) &&
             (memcmp(ur1, ur2, sizeof(ur1)) != 0);
        if (ufd >= 0) { (void)sys_close(ufd); }

        ok = ok && (sys_getrandom(gr1, sizeof(gr1), 0U) == (int64_t)sizeof(gr1)) &&
             (sys_getrandom(gr2, sizeof(gr2), 0U) == (int64_t)sizeof(gr2)) &&
             (memcmp(gr1, gr2, sizeof(gr1)) != 0);

        struct eagleos_timespec ct0, ctset, ct1;
        memset(&ct0, 0, sizeof(ct0)); memset(&ct1, 0, sizeof(ct1));
        ok = ok && (sys_clock_gettime(EAGLEOS_CLOCK_REALTIME, &ct0) == 0);
        ctset.tv_sec = ct0.tv_sec + 10;
        ctset.tv_nsec = ct0.tv_nsec;
        ok = ok && (sys_clock_settime(EAGLEOS_CLOCK_REALTIME, &ctset) == 0) &&
             (sys_clock_gettime(EAGLEOS_CLOCK_REALTIME, &ct1) == 0) &&
             (ct1.tv_sec >= ct0.tv_sec + 9);
        /* Restore original realtime clock cleanly */
        (void)sys_clock_settime(EAGLEOS_CLOCK_REALTIME, &ct0);

        crypto_ok = ok;
    }
    println(crypto_ok ? "  [PASS] Phase 20.2 Kernel CSPRNG (/dev/urandom, SYS_GETRANDOM) & SYS_CLOCK_SETTIME"
                      : "  [FAIL] Phase 20.2 Kernel CSPRNG & SYS_CLOCK_SETTIME");
    if (!crypto_ok) { failures++; }

    /* 24. v0.21.0 Demand-Paged Anonymous & File-Backed mmap + VMA fork/mprotect + /proc/self/maps */
    bool vma_ok = false;
    {
        bool ok = true;

        /* 24a. 4 MiB lazy anonymous mmap: touch only 2 pages + syscall read() into untouched page */
        size_t big_sz = 4U * 1024U * 1024U;
        uint8_t *anon = (uint8_t *)sys_mmap(NULL, big_sz,
                                            EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                                            EAGLEOS_MAP_PRIVATE | EAGLEOS_MAP_ANONYMOUS);
        ok = ok && (anon != NULL);
        if (ok) {
            /* Touch first page and last page via demand #PF (must be zero-filled) */
            ok = ok && (anon[0] == 0U) && (anon[big_sz - 1U] == 0U);
            anon[0] = 0x5AU;
            anon[big_sz - 4096U] = 0xA5U;

            /* Pass untouched middle page (offset 2 MiB) directly to sys_read() -> kernel faults it in! */
            int rfd = sys_open("/proc/version", EAGLEOS_O_RDONLY, 0U);
            int64_t rn = (rfd >= 0) ? sys_read(rfd, anon + 2U * 1024U * 1024U, 64U) : -1;
            if (rfd >= 0) { (void)sys_close(rfd); }
            ok = ok && (rn > 7) && (memcmp(anon + 2U * 1024U * 1024U, "EagleOS", 7U) == 0);

            /* mprotect on untouched + touched sub-range (tests VMA splitting) */
            ok = ok && (sys_mprotect(anon + 4096U, 8192U, EAGLEOS_PROT_READ) == 0);
            /* Reading untouched RO sub-range faults in a zero page cleanly */
            ok = ok && (anon[4096U] == 0U) && (anon[8192U] == 0U);

            /* Fork: parent & child share touched page CoW, and child faults untouched page independently */
            int vpid = sys_fork();
            if (vpid == 0) {
                if (anon[0] != 0x5AU) { sys_exit(2); }
                anon[0] = 0xEEU; /* CoW split */
                anon[1024U * 1024U] = 0x77U; /* Demand fault in child only */
                sys_exit(0);
            } else if (vpid > 0) {
                int vst = -1;
                ok = ok && (sys_waitpid(vpid, &vst) == vpid) && (vst == 0);
                ok = ok && (anon[0] == 0x5AU) && (anon[1024U * 1024U] == 0U);
            } else {
                ok = false;
            }
        }

        /* 24b. Demand-paged file-backed MAP_PRIVATE mmap surviving close(fd) + tail zero-fill */
        const char *df_path = "/tmp_vma_file.bin";
        (void)sys_unlink(df_path);
        int vma_dfd = sys_open(df_path, EAGLEOS_O_CREAT | EAGLEOS_O_RDWR | EAGLEOS_O_TRUNC, 0644U);
        if (vma_dfd >= 0) {
            char pattern[64];
            for (int k = 0; k < 64; k++) { pattern[k] = (char)('A' + (k % 26)); }
            ok = ok && (sys_write(vma_dfd, pattern, 64U) == 64);
            uint8_t *fm = (uint8_t *)sys_mmap_file(NULL, 64U,
                                                   EAGLEOS_PROT_READ | EAGLEOS_PROT_WRITE,
                                                   EAGLEOS_MAP_PRIVATE, vma_dfd, 0);
            /* Close FD immediately before touching any byte (POSIX demand-paging invariant!) */
            (void)sys_close(vma_dfd);
            ok = ok && (fm != NULL);
            if (fm != NULL) {
                ok = ok && (memcmp(fm, pattern, 64U) == 0) && (fm[64] == 0U) && (fm[4095] == 0U);
                fm[0] = '!'; /* Private write must not fail */
                ok = ok && (fm[0] == '!');

                /* Verify /proc/self/maps lists both [anon] and [file] VMAs */
                char mbuf[1024];
                memset(mbuf, 0, sizeof(mbuf));
                int mfd2 = sys_open("/proc/self/maps", EAGLEOS_O_RDONLY, 0U);
                int64_t mr = (mfd2 >= 0) ? sys_read(mfd2, mbuf, sizeof(mbuf) - 1U) : -1;
                if (mfd2 >= 0) { (void)sys_close(mfd2); }
                bool saw_anon = false, saw_file = false;
                for (int64_t k = 0; k + 6 <= mr; k++) {
                    if (memcmp(mbuf + k, "[anon]", 6U) == 0) { saw_anon = true; }
                    if (memcmp(mbuf + k, "[file]", 6U) == 0) { saw_file = true; }
                }
                ok = ok && saw_anon && saw_file;
                ok = ok && (sys_munmap(fm, 4096U) == 0);
            }
            (void)sys_unlink(df_path);
        } else {
            ok = false;
        }

        if (anon != NULL) {
            ok = ok && (sys_munmap(anon, big_sz) == 0);
        }
        vma_ok = ok;
    }
    println(vma_ok ? "  [PASS] v0.21.0 Demand-paged mmap (4MiB anon, file post-close, VMA split/fork, /proc/self/maps)"
                   : "  [FAIL] v0.21.0 Demand-paged mmap & /proc/self/maps");
    if (!vma_ok) { failures++; }

    /* 25. v0.21.1 Complete /proc/self/maps ([elf] + [stack] VMAs) & /rescue/ static layout */
    bool elfvma_ok = false;
    {
        bool ok = true;
        char ebuf[1024];
        memset(ebuf, 0, sizeof(ebuf));
        int efd = sys_open("/proc/self/maps", EAGLEOS_O_RDONLY, 0U);
        int64_t er = (efd >= 0) ? sys_read(efd, ebuf, sizeof(ebuf) - 1U) : -1;
        if (efd >= 0) { (void)sys_close(efd); }

        bool saw_elf = false, saw_stack = false;
        for (int64_t k = 0; k + 7 <= er; k++) {
            if (memcmp(ebuf + k, "[elf]", 5U) == 0) { saw_elf = true; }
            if (memcmp(ebuf + k, "[stack]", 7U) == 0) { saw_stack = true; }
        }
        ok = ok && saw_elf && saw_stack;

        ok = ok && (sys_access("/rescue/sh", EAGLEOS_F_OK) == 0) &&
             (sys_access("/rescue/cat", EAGLEOS_F_OK) == 0) &&
             (sys_access("/bin/cat", EAGLEOS_F_OK) == 0);
        elfvma_ok = ok;
    }
    println(elfvma_ok ? "  [PASS] v0.21.1 Complete /proc/self/maps ([elf] + [stack] VMAs) & /rescue/ layout"
                      : "  [FAIL] v0.21.1 /proc/self/maps ([elf]/[stack]) & /rescue/ layout");
    if (!elfvma_ok) { failures++; }

    /* 26. v0.22.0 ACPI /proc/power telemetry & USTAR initramfs st_mtime */
    bool pwr_ok = false;
    {
        bool ok = true;
        char pbuf[512];
        memset(pbuf, 0, sizeof(pbuf));
        int pfd = sys_open("/proc/power", EAGLEOS_O_RDONLY, 0U);
        int64_t pr = (pfd >= 0) ? sys_read(pfd, pbuf, sizeof(pbuf) - 1U) : -1;
        if (pfd >= 0) { (void)sys_close(pfd); }

        bool saw_prof = false, saw_s5 = false;
        for (int64_t k = 0; k + 12 <= pr; k++) {
            if (memcmp(pbuf + k, "profile:", 8U) == 0)     { saw_prof = true; }
            if (memcmp(pbuf + k, "s5_poweroff:", 12U) == 0) { saw_s5 = true; }
        }
        ok = ok && saw_prof && saw_s5;

        struct eagleos_stat st_mt;
        memset(&st_mt, 0, sizeof(st_mt));
        ok = ok && (sys_stat("/bin/cat", &st_mt) == 0) && (st_mt.st_mtime_sec > 1700000000U);
        pwr_ok = ok;
    }
    println(pwr_ok ? "  [PASS] v0.22.0 ACPI /proc/power telemetry & USTAR st_mtime timestamps"
                   : "  [FAIL] v0.22.0 ACPI /proc/power telemetry & USTAR st_mtime");
    if (!pwr_ok) { failures++; }

    println(failures == 0 ? "All v0.22.0 mlibc ABI tests PASSED!" : "ABI TESTS FAILED!");
    return (failures == 0) ? 0 : 1;
}
