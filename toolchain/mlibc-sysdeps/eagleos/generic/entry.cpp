#include <stdint.h>
#include <stdlib.h>
#include <mlibc/elf/startup.h>

extern "C" void __dlapi_enter(uintptr_t *);
extern char **environ;

extern "C" void __mlibc_entry(uintptr_t *entry_stack, int (*main_fn)(int argc, char *argv[], char *env[])) {
    __dlapi_enter(entry_stack);

    int argc = static_cast<int>(entry_stack[0]);
    char **argv = reinterpret_cast<char **>(&entry_stack[1]);
    char **envp = (environ != nullptr) ? environ : (argv + argc + 1);

    auto result = main_fn(argc, argv, envp);
    exit(result);
}
