#include <eagleos_user.h>

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    if (argc < 2 || argv[1][0] == '\0') {
        write_str_fd(2, "Usage: sleep SECONDS | DURATIONms\n");
        return 1;
    }

    const char *arg = argv[1];
    size_t len = strlen(arg);
    bool is_ms = (len > 2U && arg[len - 2U] == 'm' && arg[len - 1U] == 's');

    char numbuf[32];
    size_t num_len = is_ms ? (len - 2U) : len;
    if (num_len == 0U || num_len >= sizeof(numbuf)) {
        write_str_fd(2, "sleep: invalid duration\n");
        return 1;
    }
    memcpy(numbuf, arg, num_len);
    numbuf[num_len] = '\0';

    bool ok = false;
    uint64_t val = parse_u64_str(numbuf, &ok);
    if (!ok) {
        write_str_fd(2, "sleep: invalid duration\n");
        return 1;
    }

    uint64_t ms = is_ms ? val : (val * 1000ULL);
    if (!is_ms && val > 86400ULL) {
        write_str_fd(2, "sleep: duration exceeds 86400 seconds\n");
        return 1;
    }
    (void)sys_sleep_ms(ms);
    return 0;
}
