#include <eagleos_user.h>

#define LINE_CAP     192U
#define HISTORY_MAX  16U
#define MAX_TOKENS   16U

static char history[HISTORY_MAX][LINE_CAP];
static size_t history_count = 0;

static const char *const shell_builtins[] = {
    "help", "about", "version", "clear", "echo", "pwd", "cd",
    "mkdir", "touch", "write", "rm", "rmdir", "stat", "sleep",
    "ps", "mem", "heap", "apic", "cpu", "uptime", "alloc",
    "selftest", "reboot", "halt", "exit", NULL
};

static void print_prompt(void)
{
    char cwd[EAGLEOS_PATH_MAX];
    if (sys_getcwd(cwd, sizeof(cwd)) < 0) { strlcpy(cwd, "/", sizeof(cwd)); }
    print("eagle:"); print(cwd); print("$ ");
}

static void move_cursor_left(size_t count) { while (count-- > 0U) { print("\x1b[D"); } }
static void move_cursor_right(size_t count) { while (count-- > 0U) { print("\x1b[C"); } }

static void redraw_tail(const char *buf, size_t len, size_t pos)
{
    if (pos < len) { (void)sys_write(1, buf + pos, len - pos); }
    print("\x1b[K");
    if (len > pos) { move_cursor_left(len - pos); }
}

static void replace_line(char *buf, size_t *len, size_t *pos, const char *replacement)
{
    if (*pos > 0U) { move_cursor_left(*pos); }
    strlcpy(buf, replacement, LINE_CAP);
    *len = strlen(buf);
    *pos = *len;
    if (*len > 0U) { (void)sys_write(1, buf, *len); }
    print("\x1b[K");
}

static void history_push(const char *line)
{
    if (line[0] == '\0') { return; }
    if (history_count > 0U && strcmp(history[history_count - 1U], line) == 0) { return; }
    if (history_count < HISTORY_MAX) {
        strlcpy(history[history_count++], line, LINE_CAP);
    } else {
        for (size_t i = 1U; i < HISTORY_MAX; i++) { strlcpy(history[i - 1U], history[i], LINE_CAP); }
        strlcpy(history[HISTORY_MAX - 1U], line, LINE_CAP);
    }
}

static bool has_prefix(const char *str, const char *prefix)
{
    return strncmp(str, prefix, strlen(prefix)) == 0;
}

static void collect_match(
    const char *candidate, const char *prefix, bool is_dir,
    char *best, bool *best_is_dir, size_t *match_count
)
{
    if (!has_prefix(candidate, prefix) || strcmp(candidate, ".") == 0 || strcmp(candidate, "..") == 0) {
        return;
    }
    if (*match_count == 0U) {
        strlcpy(best, candidate, EAGLEOS_NAME_MAX + 2U);
        *best_is_dir = is_dir;
    } else {
        size_t i = 0;
        while (best[i] != '\0' && candidate[i] != '\0' && best[i] == candidate[i]) { i++; }
        best[i] = '\0';
        *best_is_dir = false;
    }
    (*match_count)++;
}

static void handle_tab_completion(char *buf, size_t *len, size_t *pos)
{
    size_t word_start = *pos;
    while (word_start > 0U && buf[word_start - 1U] != ' ' && buf[word_start - 1U] != '\t') {
        word_start--;
    }

    bool first_word = true;
    for (size_t i = 0; i < word_start; i++) {
        if (buf[i] != ' ' && buf[i] != '\t') { first_word = false; break; }
    }

    size_t tok_len = *pos - word_start;
    char token[EAGLEOS_PATH_MAX];
    if (tok_len >= sizeof(token)) { return; }
    memcpy(token, buf + word_start, tok_len);
    token[tok_len] = '\0';

    char best[EAGLEOS_NAME_MAX + 2U];
    best[0] = '\0';
    bool best_is_dir = false;
    size_t matches = 0;

    const char *prefix = token;
    char dir_path[EAGLEOS_PATH_MAX];
    strlcpy(dir_path, ".", sizeof(dir_path));

    const char *last_slash = NULL;
    for (const char *p = token; *p != '\0'; p++) {
        if (*p == '/') { last_slash = p; }
    }

    if (first_word && last_slash == NULL) {
        for (size_t i = 0; shell_builtins[i] != NULL; i++) {
            collect_match(shell_builtins[i], prefix, false, best, &best_is_dir, &matches);
        }
        struct eagleos_dirent ent;
        for (size_t idx = 0;; idx++) {
            if (sys_readdir("/bin", idx, &ent) < 0) { break; }
            if (ent.type == EAGLEOS_TYPE_FILE) {
                collect_match(ent.name, prefix, false, best, &best_is_dir, &matches);
            }
        }
    } else {
        if (last_slash != NULL) {
            size_t dlen = (size_t)(last_slash - token);
            if (dlen == 0U) { strlcpy(dir_path, "/", sizeof(dir_path)); }
            else if (dlen < sizeof(dir_path)) { memcpy(dir_path, token, dlen); dir_path[dlen] = '\0'; }
            prefix = last_slash + 1;
        }
        struct eagleos_dirent ent;
        for (size_t idx = 0;; idx++) {
            if (sys_readdir(dir_path, idx, &ent) < 0) { break; }
            collect_match(ent.name, prefix, ent.type == EAGLEOS_TYPE_DIR, best, &best_is_dir, &matches);
        }
    }

    if (matches == 0U) { return; }

    size_t prefix_len = strlen(prefix);
    size_t best_len = strlen(best);
    if (best_len > prefix_len) {
        size_t add_len = best_len - prefix_len;
        char extra_suffix = (matches == 1U) ? (best_is_dir ? '/' : ' ') : '\0';
        size_t total_add = add_len + (extra_suffix != '\0' ? 1U : 0U);
        if (*len + total_add < LINE_CAP - 1U) {
            memmove(buf + *pos + total_add, buf + *pos, *len - *pos + 1U);
            memcpy(buf + *pos, best + prefix_len, add_len);
            if (extra_suffix != '\0') { buf[*pos + add_len] = extra_suffix; }
            *len += total_add;
            (void)sys_write(1, buf + *pos, *len - *pos);
            *pos += total_add;
            print("\x1b[K");
            if (*len > *pos) { move_cursor_left(*len - *pos); }
        }
    } else if (matches > 1U) {
        putc_fd(1, '\n');
        bool printed = false;
        if (first_word && last_slash == NULL) {
            for (size_t i = 0; shell_builtins[i] != NULL; i++) {
                if (has_prefix(shell_builtins[i], prefix)) {
                    if (printed) { print("  "); }
                    print(shell_builtins[i]); printed = true;
                }
            }
            struct eagleos_dirent ent;
            for (size_t idx = 0;; idx++) {
                if (sys_readdir("/bin", idx, &ent) < 0) { break; }
                if (ent.type == EAGLEOS_TYPE_FILE && has_prefix(ent.name, prefix)) {
                    if (printed) { print("  "); }
                    print(ent.name); printed = true;
                }
            }
        } else {
            struct eagleos_dirent ent;
            for (size_t idx = 0;; idx++) {
                if (sys_readdir(dir_path, idx, &ent) < 0) { break; }
                if (strcmp(ent.name, ".") == 0 || strcmp(ent.name, "..") == 0) { continue; }
                if (has_prefix(ent.name, prefix)) {
                    if (printed) { print("  "); }
                    print(ent.name);
                    if (ent.type == EAGLEOS_TYPE_DIR) { putc_fd(1, '/'); }
                    printed = true;
                }
            }
        }
        putc_fd(1, '\n');
        print_prompt();
        if (*len > 0U) { (void)sys_write(1, buf, *len); }
        if (*len > *pos) { move_cursor_left(*len - *pos); }
    }
}

static bool read_line_interactive(char *buf, size_t cap)
{
    size_t len = 0, pos = 0, hist_idx = history_count;
    buf[0] = '\0';

    for (;;) {
        char ch = '\0';
        if (sys_read(0, &ch, 1U) <= 0) { continue; }
        if (ch == '\r') { ch = '\n'; }
        if (ch == '\n') {
            if (pos < len) { move_cursor_right(len - pos); }
            putc_fd(1, '\n');
            buf[len] = '\0';
            return true;
        }
        if (ch == 0x03) {
            if (pos < len) { move_cursor_right(len - pos); }
            println("^C");
            buf[0] = '\0';
            return true;
        }
        if (ch == '\t') { handle_tab_completion(buf, &len, &pos); continue; }
        if (ch == '\b' || ch == 0x7F) {
            if (pos > 0U) {
                memmove(buf + pos - 1U, buf + pos, len - pos + 1U);
                pos--; len--;
                move_cursor_left(1U);
                redraw_tail(buf, len, pos);
            }
            continue;
        }
        if (ch == 0x1B) {
            char seq1 = '\0', seq2 = '\0';
            if (sys_read(0, &seq1, 1U) <= 0 || seq1 != '[') { continue; }
            if (sys_read(0, &seq2, 1U) <= 0) { continue; }
            if (seq2 == 'D' && pos > 0U) { pos--; move_cursor_left(1U); }
            else if (seq2 == 'C' && pos < len) { pos++; move_cursor_right(1U); }
            else if (seq2 == 'A' && hist_idx > 0U) { hist_idx--; replace_line(buf, &len, &pos, history[hist_idx]); }
            else if (seq2 == 'B') {
                if (hist_idx + 1U < history_count) { hist_idx++; replace_line(buf, &len, &pos, history[hist_idx]); }
                else if (hist_idx < history_count) { hist_idx = history_count; replace_line(buf, &len, &pos, ""); }
            } else if (seq2 == 'H' && pos > 0U) { move_cursor_left(pos); pos = 0U; }
            else if (seq2 == 'F' && pos < len) { move_cursor_right(len - pos); pos = len; }
            else if (seq2 == '3') {
                char tilde = '\0';
                (void)sys_read(0, &tilde, 1U);
                if (tilde == '~' && pos < len) {
                    memmove(buf + pos, buf + pos + 1U, len - pos);
                    len--;
                    redraw_tail(buf, len, pos);
                }
            }
            continue;
        }
        if (ch >= 0x20 && ch <= 0x7E && len + 1U < cap) {
            memmove(buf + pos + 1U, buf + pos, len - pos + 1U);
            buf[pos] = ch;
            len++; pos++;
            putc_fd(1, ch);
            if (pos < len) { redraw_tail(buf, len, pos); }
        }
    }
}

static size_t tokenize(char *line, char **argv, size_t max_args)
{
    size_t argc = 0;
    char *p = line;
    while (*p != '\0' && argc + 1U < max_args) {
        while (*p == ' ' || *p == '\t') { p++; }
        if (*p == '\0') { break; }
        argv[argc++] = p;
        while (*p != '\0' && *p != ' ' && *p != '\t') { p++; }
        if (*p != '\0') { *p++ = '\0'; }
    }
    argv[argc] = NULL;
    return argc;
}

static void cmd_help(void)
{
    println("EagleOS v0.5.0 Ring 3 Shell (/bin/sh)");
    println("External Ring 3 programs (/bin):");
    println("  hello [ARGS]       Ring 3 demo showing PID, argv, and AT_EXECFN");
    println("  ls [-la] [PATH]    List directory entries");
    println("  cat FILE [...]     Print file contents");
    println("  uname [-asrmn]     Show system name, hostname, release, arch");
    println("  faulttest [MODE]   Test Ring 3 crash isolation (null|div0|kread|badptr)");
    println("Shell built-ins & system utilities:");
    println("  pwd, cd [PATH], mkdir, touch, write PATH TEXT, rm, rmdir, stat, echo");
    println("  ps, sleep MS, uptime, mem, heap, apic, cpu, alloc, selftest, clear");
    println("  version, about, exit, reboot, halt");
    println("Editing: Left/Right arrows, Home/End, Delete, Up/Down history, Tab complete");
}

static void cmd_stat(const char *path)
{
    if (path == NULL) { println("Usage: stat PATH"); return; }
    struct eagleos_stat st;
    int rc = sys_stat(path, &st);
    if (rc < 0) { print_err("stat", path, rc); return; }
    print("Path:  "); println(path);
    print("Inode: "); print_u64(st.st_ino); println("");
    print("Type:  "); println(st.st_type == EAGLEOS_TYPE_DIR ? "directory" : "regular file");
    print("Mode:  "); print_octal_mode(st.st_mode); println("");
    print("Links: "); print_u64(st.st_nlink); println("");
    print("Size:  "); print_u64(st.st_size);
    println(st.st_type == EAGLEOS_TYPE_DIR ? " entries" : " bytes");
}

static void cmd_write(size_t argc, char **argv)
{
    if (argc < 2U) { println("Usage: write PATH TEXT..."); return; }
    int fd = sys_open(argv[1], EAGLEOS_O_WRONLY | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
    if (fd < 0) { print_err("write", argv[1], fd); return; }
    for (size_t i = 2U; i < argc; i++) {
        if (i > 2U) { (void)sys_write(fd, " ", 1U); }
        (void)sys_write(fd, argv[i], strlen(argv[i]));
    }
    (void)sys_write(fd, "\n", 1U);
    (void)sys_close(fd);
}

static void cmd_uptime(void)
{
    uint64_t ms = sys_uptime_ms(), sec = ms / 1000ULL;
    print("Uptime: "); print_u64(sec / 3600ULL); print("h ");
    print_u64((sec / 60ULL) % 60ULL); print("m ");
    print_u64(sec % 60ULL); print("s ("); print_u64(ms); println(" ms)");
}

static void run_external(const char *cmd, char **argv)
{
    char exec_path[EAGLEOS_PATH_MAX];
    if (strchr(cmd, '/') != NULL) {
        strlcpy(exec_path, cmd, sizeof(exec_path));
    } else {
        strlcpy(exec_path, "/bin/", sizeof(exec_path));
        size_t base_len = strlen(exec_path);
        strlcpy(exec_path + base_len, cmd, sizeof(exec_path) - base_len);
    }

    int pid = sys_spawn(exec_path, (const char *const *)argv);
    if (pid < 0) {
        if (pid == -ENOENT) {
            write_str_fd(2, "sh: command not found: "); write_str_fd(2, cmd); putc_fd(2, '\n');
        } else {
            print_err("sh", exec_path, pid);
        }
        return;
    }

    int status = 0;
    (void)sys_waitpid(pid, &status);
    if (status != 0) {
        print("[exit status "); print_i64(status); println("]");
    }
}

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv; (void)envp;
    char line[LINE_CAP];
    char *tokens[MAX_TOKENS];

    for (;;) {
        print_prompt();
        if (!read_line_interactive(line, sizeof(line))) { break; }
        if (line[0] == '\0') { continue; }
        history_push(line);

        size_t ntok = tokenize(line, tokens, MAX_TOKENS);
        if (ntok == 0U) { continue; }
        const char *cmd = tokens[0];

        if (strcmp(cmd, "help") == 0) { cmd_help(); }
        else if (strcmp(cmd, "about") == 0) {
            println("EagleOS v0.5.0 — independent x86-64 Unix-like OS (Path A: POSIX + mlibc).");
            println("Running standalone ELF64 programs in isolated Ring 3 address spaces.");
        } else if (strcmp(cmd, "version") == 0 || strcmp(cmd, "ver") == 0) { (void)sys_sysctl(SYSCTL_VERSION); }
        else if (strcmp(cmd, "clear") == 0) { print("\x1b[2J\x1b[H"); }
        else if (strcmp(cmd, "pwd") == 0) {
            char cwd[EAGLEOS_PATH_MAX];
            if (sys_getcwd(cwd, sizeof(cwd)) >= 0) { println(cwd); }
        } else if (strcmp(cmd, "cd") == 0) {
            const char *target = (ntok >= 2U) ? tokens[1] : "/";
            int rc = sys_chdir(target);
            if (rc < 0) { print_err("cd", target, rc); }
        } else if (strcmp(cmd, "echo") == 0) {
            for (size_t i = 1U; i < ntok; i++) { if (i > 1U) { putc_fd(1, ' '); } print(tokens[i]); }
            putc_fd(1, '\n');
        } else if (strcmp(cmd, "mkdir") == 0) {
            if (ntok < 2U) { println("Usage: mkdir PATH"); }
            else { int rc = sys_mkdir(tokens[1], 0755U); if (rc < 0) { print_err("mkdir", tokens[1], rc); } }
        } else if (strcmp(cmd, "touch") == 0) {
            if (ntok < 2U) { println("Usage: touch PATH"); }
            else {
                int fd = sys_open(tokens[1], EAGLEOS_O_WRONLY | EAGLEOS_O_CREAT, 0644U);
                if (fd < 0) { print_err("touch", tokens[1], fd); } else { (void)sys_close(fd); }
            }
        } else if (strcmp(cmd, "write") == 0) { cmd_write(ntok, tokens); }
        else if (strcmp(cmd, "rm") == 0) {
            if (ntok < 2U) { println("Usage: rm PATH"); }
            else { int rc = sys_unlink(tokens[1]); if (rc < 0) { print_err("rm", tokens[1], rc); } }
        } else if (strcmp(cmd, "rmdir") == 0) {
            if (ntok < 2U) { println("Usage: rmdir PATH"); }
            else { int rc = sys_rmdir(tokens[1]); if (rc < 0) { print_err("rmdir", tokens[1], rc); } }
        } else if (strcmp(cmd, "stat") == 0) { cmd_stat(ntok >= 2U ? tokens[1] : NULL); }
        else if (strcmp(cmd, "sleep") == 0) {
            bool ok = false;
            uint64_t ms = parse_u64_str(ntok >= 2U ? tokens[1] : NULL, &ok);
            if (!ok || ms > 60000ULL) { println("Usage: sleep MILLISECONDS (0..60000)"); }
            else {
                uint64_t t0 = sys_uptime_ms();
                (void)sys_sleep_ms(ms);
                print("Slept for "); print_u64(sys_uptime_ms() - t0); println(" ms.");
            }
        } else if (strcmp(cmd, "uptime") == 0) { cmd_uptime(); }
        else if (strcmp(cmd, "ps") == 0) { (void)sys_sysctl(SYSCTL_PS); }
        else if (strcmp(cmd, "mem") == 0) { (void)sys_sysctl(SYSCTL_MEMINFO); }
        else if (strcmp(cmd, "heap") == 0) { (void)sys_sysctl(SYSCTL_HEAPINFO); }
        else if (strcmp(cmd, "apic") == 0) { (void)sys_sysctl(SYSCTL_APICINFO); }
        else if (strcmp(cmd, "cpu") == 0) { (void)sys_sysctl(SYSCTL_CPUINFO); }
        else if (strcmp(cmd, "alloc") == 0) { (void)sys_sysctl(SYSCTL_ALLOC); }
        else if (strcmp(cmd, "selftest") == 0) { (void)sys_sysctl(SYSCTL_SELFTEST); }
        else if (strcmp(cmd, "reboot") == 0) { (void)sys_sysctl(SYSCTL_REBOOT); }
        else if (strcmp(cmd, "halt") == 0) { (void)sys_sysctl(SYSCTL_HALT); }
        else if (strcmp(cmd, "exit") == 0) { return 0; }
        else { run_external(cmd, tokens); }
    }
    return 0;
}
