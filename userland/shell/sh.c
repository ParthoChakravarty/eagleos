#include <eagleos_user.h>

#define LINE_CAP     256U
#define HISTORY_MAX  16U
#define MAX_TOKENS   48U
#define MAX_ARGS     16U
#define MAX_PIPE_CMD 6U

enum tok_kind {
    TOK_WORD = 0,
    TOK_SEMI,       /* ; */
    TOK_AND,        /* && */
    TOK_OR,         /* || */
    TOK_PIPE,       /* | */
    TOK_REDIR_OUT,  /* > */
    TOK_REDIR_APP,  /* >> */
    TOK_REDIR_IN    /* < */
};

struct token {
    enum tok_kind kind;
    char *text;
};

struct simple_cmd {
    char *argv[MAX_ARGS];
    size_t argc;
    const char *redir_in;
    const char *redir_out;
    bool redir_append;
};

static char history[HISTORY_MAX][LINE_CAP];
static size_t history_count = 0;

static const char *const shell_builtins[] = {
    "help", "about", "version", "clear", "echo", "pwd", "cd",
    "mkdir", "touch", "write", "rm", "rmdir", "stat",
    "ps", "uptime", "mem", "heap", "apic", "cpu", "pci", "lspci", "i2c", "usb", "lsusb", "lsblk", "audio", "power", "nvme", "mount", "umount", "eject", "alloc",
    "selftest", "kill", "reboot", "shutdown", "poweroff", "halt", "exit",
    NULL
};

static void set_tty_fg(int pid, bool cooked_mode)
{
    struct eagleos_termios t;
    if (sys_ioctl(0, EAGLEOS_TCGETS, &t) == 0) {
        if (cooked_mode) {
            t.c_lflag |= (EAGLEOS_ISIG | EAGLEOS_ICANON | EAGLEOS_ECHO);
        } else {
            t.c_lflag &= ~(EAGLEOS_ISIG | EAGLEOS_ICANON | EAGLEOS_ECHO);
        }
        (void)sys_ioctl(0, EAGLEOS_TCSETS, &t);
    }
    (void)sys_ioctl(0, EAGLEOS_TIOCSPGRP, &pid);
}

static const char *sh_path = "/bin:/mnt/bin";
static char **sh_envp = NULL;

static void print_prompt(void)
{
    char cwd[EAGLEOS_PATH_MAX];
    if (sys_getcwd(cwd, sizeof(cwd)) < 0) { strlcpy(cwd, "/", sizeof(cwd)); }
    print("\x1b[1;36meagle\x1b[0m:\x1b[32m");
    print(cwd);
    print("\x1b[0m$ ");
}

static void move_cursor_left(size_t count)
{
    while (count-- > 0U) { print("\x1b[D"); }
}

static void move_cursor_right(size_t count)
{
    while (count-- > 0U) { print("\x1b[C"); }
}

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
        for (size_t i = 1U; i < HISTORY_MAX; i++) {
            strlcpy(history[i - 1U], history[i], LINE_CAP);
        }
        strlcpy(history[HISTORY_MAX - 1U], line, LINE_CAP);
    }
}

static bool has_prefix(const char *str, const char *prefix)
{
    return strncmp(str, prefix, strlen(prefix)) == 0;
}

static void collect_match(
    const char *candidate,
    const char *prefix,
    bool is_dir,
    char *best,
    bool *best_is_dir,
    size_t *match_count
)
{
    if (!has_prefix(candidate, prefix)) { return; }
    if (strcmp(candidate, ".") == 0 || strcmp(candidate, "..") == 0) { return; }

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

static bool needs_shell_escape(char c)
{
    return (c == ' ' || c == '\t' || c == '"' || c == '\'' || c == '\\' ||
            c == ';' || c == '&' || c == '|' || c == '<' || c == '>');
}

static void handle_tab_completion(char *buf, size_t *len, size_t *pos)
{
    size_t word_start = 0U;
    bool in_word = false;
    bool first_word = true;
    char quote = '\0';

    for (size_t i = 0U; i < *pos; i++) {
        char c = buf[i];
        if (quote == '\0') {
            if (c == '\\' && i + 1U < *pos) {
                if (!in_word) { word_start = i; in_word = true; }
                i++;
                continue;
            }
            if (c == ' ' || c == '\t') {
                if (in_word) { first_word = false; in_word = false; }
                continue;
            }
            if (c == ';' || c == '|' || c == '&' || c == '<' || c == '>') {
                in_word = false;
                first_word = (c == ';' || c == '|' || c == '&');
                continue;
            }
            if (!in_word) { word_start = i; in_word = true; }
            if (c == '"' || c == '\'') { quote = c; }
        } else if (quote == '"') {
            if (c == '\\' && i + 1U < *pos) { i++; continue; }
            if (c == '"') { quote = '\0'; }
        } else {
            if (c == '\'') { quote = '\0'; }
        }
    }
    if (!in_word) { word_start = *pos; }

    char token[EAGLEOS_PATH_MAX];
    size_t tpos = 0U;
    char tq = '\0';
    for (size_t i = word_start; i < *pos && tpos + 1U < sizeof(token); i++) {
        char c = buf[i];
        if (tq == '\0') {
            if (c == '\\' && i + 1U < *pos) { token[tpos++] = buf[++i]; }
            else if (c == '"' || c == '\'') { tq = c; }
            else { token[tpos++] = c; }
        } else if (tq == '"') {
            if (c == '\\' && i + 1U < *pos &&
                (buf[i + 1U] == '"' || buf[i + 1U] == '\\' ||
                 buf[i + 1U] == '$' || buf[i + 1U] == '`')) {
                token[tpos++] = buf[++i];
            } else if (c == '"') { tq = '\0'; }
            else { token[tpos++] = c; }
        } else {
            if (c == '\'') { tq = '\0'; }
            else { token[tpos++] = c; }
        }
    }
    token[tpos] = '\0';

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

    if (first_word && last_slash == NULL && quote == '\0') {
        for (size_t i = 0; shell_builtins[i] != NULL; i++) {
            collect_match(shell_builtins[i], prefix, false, best, &best_is_dir, &matches);
        }
        const char *path_cursor = sh_path;
        while (*path_cursor != '\0') {
            const char *colon = strchr(path_cursor, ':');
            size_t dlen = colon ? (size_t)(colon - path_cursor) : strlen(path_cursor);
            if (dlen > 0U && dlen < sizeof(dir_path)) {
                memcpy(dir_path, path_cursor, dlen);
                dir_path[dlen] = '\0';
                struct eagleos_dirent ent;
                for (size_t idx = 0;; idx++) {
                    if (sys_readdir(dir_path, idx, &ent) < 0) { break; }
                    if (ent.type == EAGLEOS_TYPE_FILE) {
                        collect_match(ent.name, prefix, false, best, &best_is_dir, &matches);
                    }
                }
            }
            if (!colon) { break; }
            path_cursor = colon + 1;
        }
    } else {
        if (last_slash != NULL) {
            size_t dlen = (size_t)(last_slash - token);
            if (dlen == 0U) { strlcpy(dir_path, "/", sizeof(dir_path)); }
            else if (dlen < sizeof(dir_path)) {
                memcpy(dir_path, token, dlen);
                dir_path[dlen] = '\0';
            }
            prefix = last_slash + 1;
        }
        struct eagleos_dirent ent;
        for (size_t idx = 0;; idx++) {
            if (sys_readdir(dir_path, idx, &ent) < 0) { break; }
            collect_match(ent.name, prefix, ent.type == EAGLEOS_TYPE_DIR,
                          best, &best_is_dir, &matches);
        }
    }

    if (matches == 0U) { return; }

    size_t prefix_len = strlen(prefix);
    size_t best_len = strlen(best);
    if (best_len > prefix_len || matches == 1U) {
        char ins[EAGLEOS_PATH_MAX];
        size_t ins_len = 0U;
        for (size_t k = prefix_len; k < best_len && ins_len + 2U < sizeof(ins); k++) {
            char ch = best[k];
            if (quote == '\0') {
                if (needs_shell_escape(ch)) { ins[ins_len++] = '\\'; }
                ins[ins_len++] = ch;
            } else if (quote == '"') {
                if (ch == '"' || ch == '\\') { ins[ins_len++] = '\\'; }
                ins[ins_len++] = ch;
            } else {
                ins[ins_len++] = ch;
            }
        }
        if (matches == 1U && ins_len + 2U < sizeof(ins)) {
            if (best_is_dir) {
                ins[ins_len++] = '/';
            } else {
                if (quote != '\0') { ins[ins_len++] = quote; }
                ins[ins_len++] = ' ';
            }
        }
        if (ins_len > 0U && *len + ins_len < LINE_CAP - 1U) {
            memmove(buf + *pos + ins_len, buf + *pos, *len - *pos + 1U);
            memcpy(buf + *pos, ins, ins_len);
            *len += ins_len;
            (void)sys_write(1, buf + *pos, *len - *pos);
            *pos += ins_len;
            print("\x1b[K");
            if (*len > *pos) { move_cursor_left(*len - *pos); }
        }
    } else if (matches > 1U) {
        putc_fd(1, '\n');
        bool printed = false;
        if (first_word && last_slash == NULL && quote == '\0') {
            for (size_t i = 0; shell_builtins[i] != NULL; i++) {
                if (has_prefix(shell_builtins[i], prefix)) {
                    if (printed) { print("  "); }
                    print(shell_builtins[i]); printed = true;
                }
            }
            const char *path_cursor = sh_path;
            while (*path_cursor != '\0') {
                const char *colon = strchr(path_cursor, ':');
                size_t dlen = colon ? (size_t)(colon - path_cursor) : strlen(path_cursor);
                if (dlen > 0U && dlen < sizeof(dir_path)) {
                    memcpy(dir_path, path_cursor, dlen);
                    dir_path[dlen] = '\0';
                    struct eagleos_dirent ent;
                    for (size_t idx = 0;; idx++) {
                        if (sys_readdir(dir_path, idx, &ent) < 0) { break; }
                        if (ent.type == EAGLEOS_TYPE_FILE && has_prefix(ent.name, prefix)) {
                            if (printed) { print("  "); }
                            print(ent.name); printed = true;
                        }
                    }
                }
                if (!colon) { break; }
                path_cursor = colon + 1;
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

    /* Disable ISIG while editing at the shell prompt so Ctrl+C cancels line. */
    set_tty_fg(sys_getpid(), false);

    for (;;) {
        char ch = '\0';
        int64_t r = sys_read(0, &ch, 1U);
        if (r == 0) { return false; }
        if (r < 0) { continue; }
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
        if (ch == '\t') {
            handle_tab_completion(buf, &len, &pos);
            continue;
        }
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
            if (seq2 == 'D') { if (pos > 0U) { pos--; move_cursor_left(1U); } }
            else if (seq2 == 'C') { if (pos < len) { pos++; move_cursor_right(1U); } }
            else if (seq2 == 'A') {
                if (hist_idx > 0U) { hist_idx--; replace_line(buf, &len, &pos, history[hist_idx]); }
            } else if (seq2 == 'B') {
                if (hist_idx + 1U < history_count) {
                    hist_idx++; replace_line(buf, &len, &pos, history[hist_idx]);
                } else if (hist_idx < history_count) {
                    hist_idx = history_count; replace_line(buf, &len, &pos, "");
                }
            } else if (seq2 == 'H') { if (pos > 0U) { move_cursor_left(pos); pos = 0U; } }
            else if (seq2 == 'F') { if (pos < len) { move_cursor_right(len - pos); pos = len; } }
            else if (seq2 == '3') {
                char tilde = '\0';
                (void)sys_read(0, &tilde, 1U);
                if (tilde == '~' && pos < len) {
                    memmove(buf + pos, buf + pos + 1U, len - pos);
                    len--; redraw_tail(buf, len, pos);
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

/* Lexer supporting quotes ("...", '...'), ;, &&, ||, |, >, >>, <. */
static size_t lex_line(const char *line, char *pool, size_t pool_cap,
                       struct token *out, size_t max_toks)
{
    size_t ntok = 0;
    size_t pool_pos = 0;
    const char *p = line;

    while (*p != '\0' && ntok < max_toks) {
        while (*p == ' ' || *p == '\t') { p++; }
        if (*p == '\0') { break; }

        if (*p == ';') {
            out[ntok++] = (struct token){ TOK_SEMI, NULL };
            p++;
            continue;
        }
        if (*p == '&' && p[1] == '&') {
            out[ntok++] = (struct token){ TOK_AND, NULL };
            p += 2;
            continue;
        }
        if (*p == '|') {
            if (p[1] == '|') {
                out[ntok++] = (struct token){ TOK_OR, NULL };
                p += 2;
            } else {
                out[ntok++] = (struct token){ TOK_PIPE, NULL };
                p++;
            }
            continue;
        }
        if (*p == '>') {
            if (p[1] == '>') {
                out[ntok++] = (struct token){ TOK_REDIR_APP, NULL };
                p += 2;
            } else {
                out[ntok++] = (struct token){ TOK_REDIR_OUT, NULL };
                p++;
            }
            continue;
        }
        if (*p == '<') {
            out[ntok++] = (struct token){ TOK_REDIR_IN, NULL };
            p++;
            continue;
        }

        if (pool_pos + 1U >= pool_cap) { break; }
        char *word = pool + pool_pos;
        char quote = '\0';

        while (*p != '\0') {
            if (quote == '\0') {
                if (*p == ' ' || *p == '\t' || *p == ';' || *p == '|' ||
                    *p == '>' || *p == '<' || (*p == '&' && p[1] == '&')) {
                    break;
                }
                if (*p == '\\' && p[1] != '\0') {
                    p++;
                    if (pool_pos + 2U < pool_cap) { pool[pool_pos++] = *p; }
                    p++;
                    continue;
                }
                if (*p == '"' || *p == '\'') {
                    quote = *p++;
                    continue;
                }
            } else {
                if (quote == '"' && *p == '\\' &&
                    (p[1] == '"' || p[1] == '\\' || p[1] == '$' || p[1] == '`')) {
                    p++;
                    if (pool_pos + 2U < pool_cap) { pool[pool_pos++] = *p; }
                    p++;
                    continue;
                }
                if (*p == quote) {
                    quote = '\0';
                    p++;
                    continue;
                }
            }
            if (pool_pos + 2U < pool_cap) {
                pool[pool_pos++] = *p;
            }
            p++;
        }
        pool[pool_pos++] = '\0';
        out[ntok++] = (struct token){ TOK_WORD, word };
    }

    return ntok;
}

static bool is_builtin_name(const char *cmd)
{
    for (size_t i = 0; shell_builtins[i] != NULL; i++) {
        if (strcmp(cmd, shell_builtins[i]) == 0) { return true; }
    }
    return false;
}

static void cmd_help(void)
{
    println("\x1b[1;36mEagleOS v0.9.0 Ring 3 Shell (/bin/sh)\x1b[0m");
    println("External Ring 3 programs (/bin):");
    println("  hello, ls [-la1], cat [FILE...], uname [-a], grep [-inv c] PAT");
    println("  wc [-lwc] [FILE], ln TARGET LINK, date, sleep MS, forktest, abitest, faulttest");
    println("Shell built-ins:");
    println("  pwd, cd, mkdir, touch, write, rm, rmdir, stat, echo, kill PID [SIG]");
    println("  ps, uptime, mem, heap, apic, cpu, pci, mount, alloc, selftest, clear, exit, reboot, shutdown, poweroff, halt");
    println("Operators: cmd1 && cmd2, cmd1 || cmd2, cmd1 ; cmd2, cmd1 | cmd2, >, >>, <, quotes");
    println("Keys:      Left/Right/Home/End/Delete, Up/Down history, Tab complete, Ctrl+C (SIGINT)");
}

static int run_builtin(size_t argc, char **argv, bool *should_exit)
{
    const char *cmd = argv[0];

    if (strcmp(cmd, "help") == 0) { cmd_help(); return 0; }
    if (strcmp(cmd, "about") == 0) {
        println("EagleOS v0.9.0 — independent x86-64 Unix-like OS (Path A: POSIX + mlibc).");
        println("Features fork()+CoW, execve(), pipe(), mmap()/brk(), signals, UTF-8 AA console.");
        return 0;
    }
    if (strcmp(cmd, "version") == 0 || strcmp(cmd, "ver") == 0) {
        (void)sys_sysctl(SYSCTL_VERSION); return 0;
    }
    if (strcmp(cmd, "clear") == 0) { print("\x1b[2J\x1b[H"); return 0; }
    if (strcmp(cmd, "pwd") == 0) {
        char cwd[EAGLEOS_PATH_MAX];
        if (sys_getcwd(cwd, sizeof(cwd)) < 0) { return 1; }
        println(cwd);
        return 0;
    }
    if (strcmp(cmd, "cd") == 0) {
        const char *target = (argc >= 2U) ? argv[1] : "/";
        int rc = sys_chdir(target);
        if (rc < 0) { print_err("cd", target, rc); return 1; }
        return 0;
    }
    if (strcmp(cmd, "echo") == 0) {
        for (size_t i = 1U; i < argc; i++) {
            if (i > 1U) { putc_fd(1, ' '); }
            print(argv[i]);
        }
        putc_fd(1, '\n');
        return 0;
    }
    if (strcmp(cmd, "mkdir") == 0) {
        if (argc < 2U) { write_str_fd(2, "Usage: mkdir PATH\n"); return 1; }
        int rc = sys_mkdir(argv[1], 0755U);
        if (rc < 0) { print_err("mkdir", argv[1], rc); return 1; }
        return 0;
    }
    if (strcmp(cmd, "touch") == 0) {
        if (argc < 2U) { write_str_fd(2, "Usage: touch PATH\n"); return 1; }
        int fd = sys_open(argv[1], EAGLEOS_O_WRONLY | EAGLEOS_O_CREAT, 0644U);
        if (fd < 0) { print_err("touch", argv[1], fd); return 1; }
        (void)sys_close(fd);
        return 0;
    }
    if (strcmp(cmd, "write") == 0) {
        if (argc < 2U) { write_str_fd(2, "Usage: write PATH TEXT...\n"); return 1; }
        int fd = sys_open(argv[1], EAGLEOS_O_WRONLY | EAGLEOS_O_CREAT | EAGLEOS_O_TRUNC, 0644U);
        if (fd < 0) { print_err("write", argv[1], fd); return 1; }
        for (size_t i = 2U; i < argc; i++) {
            if (i > 2U) { (void)sys_write(fd, " ", 1U); }
            (void)sys_write(fd, argv[i], strlen(argv[i]));
        }
        (void)sys_write(fd, "\n", 1U);
        (void)sys_close(fd);
        return 0;
    }
    if (strcmp(cmd, "rm") == 0) {
        if (argc < 2U) { write_str_fd(2, "Usage: rm PATH\n"); return 1; }
        int rc = sys_unlink(argv[1]);
        if (rc < 0) { print_err("rm", argv[1], rc); return 1; }
        return 0;
    }
    if (strcmp(cmd, "rmdir") == 0) {
        if (argc < 2U) { write_str_fd(2, "Usage: rmdir PATH\n"); return 1; }
        int rc = sys_rmdir(argv[1]);
        if (rc < 0) { print_err("rmdir", argv[1], rc); return 1; }
        return 0;
    }
    if (strcmp(cmd, "stat") == 0) {
        if (argc < 2U) { write_str_fd(2, "Usage: stat PATH\n"); return 1; }
        struct eagleos_stat st;
        int rc = sys_stat(argv[1], &st);
        if (rc < 0) { print_err("stat", argv[1], rc); return 1; }
        print("Path:  "); println(argv[1]);
        print("Inode: "); print_u64(st.st_ino); println("");
        print("Type:  "); println(st.st_type == EAGLEOS_TYPE_DIR ? "directory" : (st.st_type == EAGLEOS_TYPE_CHARDEV ? "char device" : "regular file"));
        print("Mode:  "); print_octal_mode(st.st_mode); println("");
        print("Links: "); print_u64(st.st_nlink); println("");
        print("Size:  "); print_u64(st.st_size);
        println(st.st_type == EAGLEOS_TYPE_DIR ? " entries" : " bytes");
        return 0;
    }
    if (strcmp(cmd, "kill") == 0) {
        if (argc < 2U) { write_str_fd(2, "Usage: kill PID [SIG]\n"); return 1; }
        bool ok1 = false, ok2 = true;
        uint64_t pid = parse_u64_str(argv[1], &ok1);
        uint64_t sig = (argc >= 3U) ? parse_u64_str(argv[2], &ok2) : (uint64_t)SIGTERM;
        if (!ok1 || !ok2) { write_str_fd(2, "kill: invalid pid/signal\n"); return 1; }
        int rc = sys_kill((int)pid, (int)sig);
        if (rc < 0) { print_err("kill", argv[1], rc); return 1; }
        return 0;
    }
    if (strcmp(cmd, "uptime") == 0) {
        uint64_t ms = sys_uptime_ms();
        uint64_t sec = ms / 1000ULL;
        print("Uptime: "); print_u64(sec / 3600ULL); print("h ");
        print_u64((sec / 60ULL) % 60ULL); print("m ");
        print_u64(sec % 60ULL); print("s ("); print_u64(ms); println(" ms)");
        return 0;
    }
    if (strcmp(cmd, "ps") == 0)       { (void)sys_sysctl(SYSCTL_PS); return 0; }
    if (strcmp(cmd, "mem") == 0)      { (void)sys_sysctl(SYSCTL_MEMINFO); return 0; }
    if (strcmp(cmd, "heap") == 0)     { (void)sys_sysctl(SYSCTL_HEAPINFO); return 0; }
    if (strcmp(cmd, "apic") == 0)     { (void)sys_sysctl(SYSCTL_APICINFO); return 0; }
    if (strcmp(cmd, "cpu") == 0)      { (void)sys_sysctl(SYSCTL_CPUINFO); return 0; }
    if (strcmp(cmd, "pci") == 0 || strcmp(cmd, "lspci") == 0) { (void)sys_sysctl(SYSCTL_PCIINFO); return 0; }
    if (strcmp(cmd, "i2c") == 0)      { (void)sys_sysctl(SYSCTL_I2CINFO); return 0; }
    if (strcmp(cmd, "usb") == 0 || strcmp(cmd, "lsusb") == 0) { (void)sys_sysctl(SYSCTL_USBINFO); return 0; }
    if (strcmp(cmd, "lsblk") == 0)    { (void)sys_sysctl(SYSCTL_LSBLK); return 0; }
    if (strcmp(cmd, "audio") == 0)    { (void)sys_sysctl(SYSCTL_AUDIOINFO); return 0; }
    if (strcmp(cmd, "power") == 0)    { (void)sys_sysctl(SYSCTL_POWERINFO); return 0; }
    if (strcmp(cmd, "nvme") == 0)     { (void)sys_sysctl(SYSCTL_NVMEINFO); return 0; }
    if (strcmp(cmd, "mount") == 0)    { (void)sys_sysctl(SYSCTL_MOUNTS); return 0; }
    if (strcmp(cmd, "umount") == 0 || strcmp(cmd, "eject") == 0) {
        bool is_eject = (strcmp(cmd, "eject") == 0);
        const char *target = (argc >= 2U) ? argv[1] : (is_eject ? "/usb" : NULL);
        if (target == NULL) {
            println("usage: umount <mountpoint>  |  eject [mountpoint]");
            return 1;
        }
        int rc = sys_umount(target, is_eject ? VFS_UMOUNT_FORCE : 0U);
        if (rc < 0) {
            print_err(cmd, target, rc);
            return 1;
        }
        print(is_eject ? "Safely ejected " : "Unmounted ");
        println(target);
        return 0;
    }
    if (strcmp(cmd, "alloc") == 0)    { (void)sys_sysctl(SYSCTL_ALLOC); return 0; }
    if (strcmp(cmd, "selftest") == 0) { (void)sys_sysctl(SYSCTL_SELFTEST); return 0; }
    if (strcmp(cmd, "reboot") == 0)   { (void)sys_sysctl(SYSCTL_REBOOT); return 0; }
    if (strcmp(cmd, "halt") == 0)     { (void)sys_sysctl(SYSCTL_HALT); return 0; }
    if (strcmp(cmd, "shutdown") == 0 || strcmp(cmd, "poweroff") == 0) { (void)sys_sysctl(SYSCTL_POWEROFF); return 0; }
    if (strcmp(cmd, "exit") == 0)     { if (should_exit != NULL) { *should_exit = true; } return 0; }
    return 127;
}

static bool apply_redirections(const struct simple_cmd *cmd)
{
    if (cmd->redir_in != NULL) {
        int fd = sys_open(cmd->redir_in, EAGLEOS_O_RDONLY, 0);
        if (fd < 0) { print_err("sh", cmd->redir_in, fd); return false; }
        (void)sys_dup2(fd, 0);
        if (fd != 0) { (void)sys_close(fd); }
    }
    if (cmd->redir_out != NULL) {
        uint32_t flags = EAGLEOS_O_WRONLY | EAGLEOS_O_CREAT |
                         (cmd->redir_append ? EAGLEOS_O_APPEND : EAGLEOS_O_TRUNC);
        int fd = sys_open(cmd->redir_out, flags, 0644U);
        if (fd < 0) { print_err("sh", cmd->redir_out, fd); return false; }
        (void)sys_dup2(fd, 1);
        if (fd != 1) { (void)sys_close(fd); }
    }
    return true;
}

static int run_pipeline(const struct simple_cmd *cmds, size_t ncmds, bool *should_exit)
{
    if (ncmds == 0U) { return 0; }

    /* Single built-in with no redirection runs directly in the shell process (e.g. cd, exit). */
    if (ncmds == 1U && cmds[0].argc > 0U && is_builtin_name(cmds[0].argv[0]) &&
        cmds[0].redir_in == NULL && cmds[0].redir_out == NULL) {
        return run_builtin(cmds[0].argc, (char **)cmds[0].argv, should_exit);
    }

    int pipes[MAX_PIPE_CMD - 1U][2];
    for (size_t i = 0; i + 1U < ncmds; i++) {
        if (sys_pipe(pipes[i]) < 0) {
            for (size_t j = 0; j < i; j++) {
                (void)sys_close(pipes[j][0]);
                (void)sys_close(pipes[j][1]);
            }
            write_str_fd(2, "sh: pipe failed\n");
            return 1;
        }
    }

    int pids[MAX_PIPE_CMD];
    for (size_t i = 0; i < ncmds; i++) { pids[i] = -1; }
    int pgid = 0;

    for (size_t i = 0; i < ncmds; i++) {
        int pid = sys_fork();
        if (pid < 0) {
            write_str_fd(2, "sh: fork failed\n");
            break;
        }
        if (pid == 0) {
            (void)sys_setpgid(0, (pgid > 0) ? pgid : 0);
            (void)sys_sigaction(SIGINT, SIG_DFL);
            /* Child: wire stdin/stdout to pipes and close all raw pipe ends. */
            if (i > 0U) {
                (void)sys_dup2(pipes[i - 1U][0], 0);
            }
            if (i + 1U < ncmds) {
                (void)sys_dup2(pipes[i][1], 1);
            }
            for (size_t j = 0; j + 1U < ncmds; j++) {
                (void)sys_close(pipes[j][0]);
                (void)sys_close(pipes[j][1]);
            }

            if (!apply_redirections(&cmds[i])) {
                sys_exit(1);
            }

            if (cmds[i].argc == 0U) {
                sys_exit(0);
            }

            if (is_builtin_name(cmds[i].argv[0])) {
                int brc = run_builtin(cmds[i].argc, (char **)cmds[i].argv, NULL);
                sys_exit(brc);
            }

            char exec_path[EAGLEOS_PATH_MAX];
            int erc = -ENOENT;
            if (strchr(cmds[i].argv[0], '/') != NULL) {
                strlcpy(exec_path, cmds[i].argv[0], sizeof(exec_path));
                erc = sys_execve(exec_path, (const char *const *)cmds[i].argv, (const char *const *)sh_envp);
            } else {
                const char *p = sh_path;
                while (*p != '\0') {
                    const char *colon = strchr(p, ':');
                    size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
                    if (dlen > 0U && dlen + 1U < sizeof(exec_path)) {
                        memcpy(exec_path, p, dlen);
                        if (exec_path[dlen - 1U] != '/') {
                            exec_path[dlen++] = '/';
                        }
                        strlcpy(exec_path + dlen, cmds[i].argv[0], sizeof(exec_path) - dlen);
                        erc = sys_execve(exec_path, (const char *const *)cmds[i].argv, (const char *const *)sh_envp);
                        if (erc != -ENOENT) { break; }
                    }
                    if (!colon) { break; }
                    p = colon + 1;
                }
            }

            if (erc == -ENOENT) {
                write_str_fd(2, "sh: command not found: ");
                write_str_fd(2, cmds[i].argv[0]);
                putc_fd(2, '\n');
                sys_exit(127);
            }
            print_err("sh", exec_path, erc);
            sys_exit(126);
        }

        pids[i] = pid;
        if (pgid == 0) {
            pgid = pid;
        }
        (void)sys_setpgid(pid, pgid);
        if (i == 0U) {
            /* Give the entire foreground pipeline process group Ctrl+C SIGINT focus. */
            set_tty_fg(pgid, true);
        }
    }

    /* Parent closes all pipe FDs so downstream readers see EOF cleanly. */
    for (size_t i = 0; i + 1U < ncmds; i++) {
        (void)sys_close(pipes[i][0]);
        (void)sys_close(pipes[i][1]);
    }

    int last_status = 0;
    for (size_t i = 0; i < ncmds; i++) {
        if (pids[i] > 0) {
            int st = 0;
            (void)sys_waitpid(pids[i], &st);
            if (i == ncmds - 1U) {
                last_status = st;
            }
        }
    }

    set_tty_fg(0, false);
    return last_status;
}

static int execute_line(const char *line, bool *should_exit)
{
    char pool[LINE_CAP * 2U];
    struct token toks[MAX_TOKENS];
    size_t ntok = lex_line(line, pool, sizeof(pool), toks, MAX_TOKENS);
    if (ntok == 0U) { return 0; }

    size_t idx = 0;
    int last_status = 0;
    enum tok_kind pending_op = TOK_SEMI;

    while (idx < ntok && !(*should_exit)) {
        /* Parse one pipeline (cmd1 | cmd2 | ...) up to ;, &&, or ||. */
        struct simple_cmd cmds[MAX_PIPE_CMD];
        size_t ncmds = 0;
        bool parse_err = false;

        while (idx < ntok &&
               toks[idx].kind != TOK_SEMI &&
               toks[idx].kind != TOK_AND &&
               toks[idx].kind != TOK_OR) {
            if (ncmds >= MAX_PIPE_CMD) {
                write_str_fd(2, "sh: pipeline too long\n");
                parse_err = true;
                break;
            }
            struct simple_cmd *c = &cmds[ncmds];
            memset(c, 0, sizeof(*c));

            while (idx < ntok &&
                   toks[idx].kind != TOK_PIPE &&
                   toks[idx].kind != TOK_SEMI &&
                   toks[idx].kind != TOK_AND &&
                   toks[idx].kind != TOK_OR) {
                if (toks[idx].kind == TOK_WORD) {
                    if (c->argc + 1U < MAX_ARGS) {
                        c->argv[c->argc++] = toks[idx].text;
                    }
                    idx++;
                } else if (toks[idx].kind == TOK_REDIR_OUT ||
                           toks[idx].kind == TOK_REDIR_APP ||
                           toks[idx].kind == TOK_REDIR_IN) {
                    enum tok_kind rk = toks[idx].kind;
                    idx++;
                    if (idx >= ntok || toks[idx].kind != TOK_WORD) {
                        write_str_fd(2, "sh: syntax error near redirection\n");
                        parse_err = true;
                        break;
                    }
                    if (rk == TOK_REDIR_IN) {
                        c->redir_in = toks[idx].text;
                    } else {
                        c->redir_out = toks[idx].text;
                        c->redir_append = (rk == TOK_REDIR_APP);
                    }
                    idx++;
                } else {
                    break;
                }
            }
            c->argv[c->argc] = NULL;
            if (parse_err) { break; }
            if (c->argc > 0U || c->redir_in != NULL || c->redir_out != NULL) {
                ncmds++;
            }
            if (idx < ntok && toks[idx].kind == TOK_PIPE) {
                idx++;
            }
        }

        if (parse_err) { return 2; }

        bool should_run = true;
        if (pending_op == TOK_AND && last_status != 0) { should_run = false; }
        if (pending_op == TOK_OR  && last_status == 0) { should_run = false; }

        if (should_run && ncmds > 0U) {
            last_status = run_pipeline(cmds, ncmds, should_exit);
        }

        if (idx < ntok) {
            pending_op = toks[idx].kind;
            idx++;
        }
    }

    return last_status;
}

int main(int argc, char **argv, char **envp)
{
    (void)argc; (void)argv;
    sh_envp = envp;
    if (envp != NULL) {
        for (size_t i = 0; envp[i] != NULL; i++) {
            const char *e = envp[i];
            if (e[0] == 'P' && e[1] == 'A' && e[2] == 'T' && e[3] == 'H' && e[4] == '=' && e[5] != '\0') {
                sh_path = e + 5;
                break;
            }
        }
    }
    (void)sys_setpgid(0, 0);
    set_tty_fg(sys_getpid(), false);
    (void)sys_sigaction(SIGINT, SIG_IGN);

    char line[LINE_CAP];
    bool should_exit = false;

    for (;;) {
        print_prompt();
        if (!read_line_interactive(line, sizeof(line))) { break; }
        if (line[0] == '\0') { continue; }
        history_push(line);

        int status = execute_line(line, &should_exit);
        if (should_exit) { break; }
        if (status > 128 && status != 130) {
            print("\x1b[31m[exit status "); print_i64(status); println("]\x1b[0m");
        }
    }
    return 0;
}
