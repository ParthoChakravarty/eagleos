#include <eagleos_user.h>

static char to_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool contains_pat(const char *line, const char *pat, bool ignore_case)
{
    size_t plen = strlen(pat);
    if (plen == 0U) { return true; }
    for (size_t i = 0; line[i] != '\0'; i++) {
        size_t j = 0;
        while (j < plen && line[i + j] != '\0') {
            char a = ignore_case ? to_lower(line[i + j]) : line[i + j];
            char b = ignore_case ? to_lower(pat[j]) : pat[j];
            if (a != b) { break; }
            j++;
        }
        if (j == plen) { return true; }
    }
    return false;
}

static uint64_t grep_fd(
    int fd,
    const char *prefix,
    const char *pat,
    bool ignore_case,
    bool invert,
    bool line_nums,
    bool count_only
)
{
    char line[512];
    size_t len = 0;
    uint64_t lineno = 0;
    uint64_t matches = 0;
    char ch = '\0';

    for (;;) {
        int64_t n = sys_read(fd, &ch, 1U);
        if (n <= 0) {
            if (len > 0U) {
                line[len] = '\0';
                lineno++;
                bool m = contains_pat(line, pat, ignore_case);
                if (invert) { m = !m; }
                if (m) {
                    matches++;
                    if (!count_only) {
                        if (prefix != NULL) { print(prefix); print(":"); }
                        if (line_nums) { print_u64(lineno); print(":"); }
                        println(line);
                    }
                }
            }
            break;
        }
        if (ch == '\n') {
            line[len] = '\0';
            lineno++;
            bool m = contains_pat(line, pat, ignore_case);
            if (invert) { m = !m; }
            if (m) {
                matches++;
                if (!count_only) {
                    if (prefix != NULL) { print(prefix); print(":"); }
                    if (line_nums) { print_u64(lineno); print(":"); }
                    println(line);
                }
            }
            len = 0;
        } else if (ch != '\r' && len + 1U < sizeof(line)) {
            line[len++] = ch;
        }
    }

    if (count_only) {
        if (prefix != NULL) { print(prefix); print(":"); }
        print_u64(matches);
        println("");
    }
    return matches;
}

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    bool ignore_case = false, invert = false, line_nums = false, count_only = false;
    const char *pattern = NULL;
    int first_file = argc;

    for (int i = 1; i < argc; i++) {
        if (pattern == NULL && argv[i][0] == '-' && argv[i][1] != '\0') {
            for (size_t j = 1U; argv[i][j] != '\0'; j++) {
                switch (argv[i][j]) {
                    case 'i': ignore_case = true; break;
                    case 'v': invert = true; break;
                    case 'n': line_nums = true; break;
                    case 'c': count_only = true; break;
                    default:
                        write_str_fd(2, "grep: unknown option -");
                        putc_fd(2, argv[i][j]); putc_fd(2, '\n');
                        return 2;
                }
            }
        } else if (pattern == NULL) {
            pattern = argv[i];
            first_file = i + 1;
            break;
        }
    }

    if (pattern == NULL) {
        write_str_fd(2, "Usage: grep [-inv c] PATTERN [FILE...]\n");
        return 2;
    }

    uint64_t total_matches = 0;
    int num_files = argc - first_file;
    if (num_files <= 0) {
        total_matches = grep_fd(0, NULL, pattern, ignore_case, invert, line_nums, count_only);
    } else {
        for (int i = first_file; i < argc; i++) {
            int fd = sys_open(argv[i], EAGLEOS_O_RDONLY, 0);
            if (fd < 0) { print_err("grep", argv[i], fd); continue; }
            total_matches += grep_fd(
                fd, num_files > 1 ? argv[i] : NULL,
                pattern, ignore_case, invert, line_nums, count_only
            );
            (void)sys_close(fd);
        }
    }

    return (total_matches > 0ULL) ? 0 : 1;
}
