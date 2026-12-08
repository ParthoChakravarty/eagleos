#include <eagleos_user.h>

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    const char *mode = (argc >= 2) ? argv[1] : "null";

    if (strcmp(mode, "badptr") == 0) {
        println("[faulttest] Passing kernel pointer 0xFFFFFFFF80000000 to sys_write...");
        int64_t rc = sys_write(1, (const void *)0xFFFFFFFF80000000ULL, 16U);
        if (rc == -EFAULT) {
            println("[faulttest] PASS: kernel rejected bad user pointer with -EFAULT.");
            return 0;
        }
        print("[faulttest] FAIL: unexpected return "); print_i64(rc); println("");
        return 1;
    }

    if (strcmp(mode, "div0") == 0) {
        println("[faulttest] Triggering Ring 3 Divide Error (#DE)...");
        volatile uint64_t a = 1, b = 0, c = a / b;
        (void)c;
        return 0;
    }

    if (strcmp(mode, "kread") == 0) {
        println("[faulttest] Attempting illegal Ring 3 read of kernel memory...");
        volatile uint64_t *kptr = (volatile uint64_t *)0xFFFFFFFF80000000ULL;
        volatile uint64_t val = *kptr;
        (void)val;
        return 0;
    }

    println("[faulttest] Triggering Ring 3 NULL pointer dereference (#PF)...");
    volatile uint64_t *bad = (volatile uint64_t *)0x0ULL;
    *bad = 0xDEADBEEFULL;
    return 0;
}
