#include <eagleos_user.h>

int main(int argc, char **argv, char **envp)
{
    (void)envp;
    print("Hello from EagleOS Ring 3 userland! (PID ");
    print_i64(sys_getpid());
    println(")");
    print("AT_EXECFN: ");
    println(__eagleos_execfn);
    print("argc=");
    print_i64(argc);
    println("");
    for (int i = 0; i < argc; i++) {
        print("  argv["); print_i64(i); print("] = "); println(argv[i]);
    }
    return 0;
}
