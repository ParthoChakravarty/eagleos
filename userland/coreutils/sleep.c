#include <eagleos_user.h>

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    if (argc < 2) {
        write_str_fd(2, "Usage: sleep MILLISECONDS (0..60000)\n");
        return 1;
    }
    bool ok = false;
    uint64_t ms = parse_u64_str(argv[1], &ok);
    if (!ok || ms > 60000ULL) {
        write_str_fd(2, "sleep: invalid duration (0..60000 ms)\n");
        return 1;
    }
    (void)sys_sleep_ms(ms);
    return 0;
}
