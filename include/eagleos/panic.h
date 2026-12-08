#ifndef EAGLEOS_PANIC_H
#define EAGLEOS_PANIC_H

__attribute__((noreturn))
void kpanic(const char *file, int line, const char *message);

#define PANIC(msg) kpanic(__FILE__, __LINE__, (msg))

#ifndef NDEBUG
#define KASSERT(cond)                                             \
    do {                                                          \
        if (!(cond)) {                                            \
            kpanic(__FILE__, __LINE__, "Assertion failed: " #cond); \
        }                                                         \
    } while (0)
#else
#define KASSERT(cond) ((void)0)
#endif

#endif
