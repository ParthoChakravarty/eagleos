#include <bits/ensure.h>
#include <errno.h>
#include <mlibc/all-sysdeps.hpp>
#include <mlibc/debug.hpp>
#include <mlibc/tcb.hpp>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

#include <eagleos/syscall.h>

extern "C" void __mlibc_thread_entry();

extern "C" void __mlibc_thread_trampoline(void *(*fn)(void *), Tcb *tcb, void *arg) {
    while (__atomic_load_n(&tcb->tid, __ATOMIC_ACQUIRE) == 0) {
        mlibc::sys_futex_wait(&tcb->tid, 0, nullptr);
    }

    tcb->invokeThreadFunc(reinterpret_cast<void *>(fn), arg);

    __atomic_store_n(&tcb->didExit, 1, __ATOMIC_RELEASE);
    mlibc::sys_futex_wake(&tcb->didExit);

    mlibc::sys_thread_exit();
}

namespace mlibc {

static constexpr size_t eagleos_default_stack = 0x100000;

int sys_prepare_stack(void **stack, void *entry, void *user_arg, void *tcb,
                      size_t *stack_size, size_t *guard_size, void **stack_base) {
    *guard_size = 0;
    if (!*stack_size) {
        *stack_size = eagleos_default_stack;
    }

    if (!*stack) {
        void *mem = mmap(nullptr, *stack_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) {
            return errno ? errno : ENOMEM;
        }
        *stack_base = mem;
    } else {
        *stack_base = *stack;
    }

    uintptr_t top = (reinterpret_cast<uintptr_t>(*stack_base) + *stack_size) & ~static_cast<uintptr_t>(15);
    auto *sp = reinterpret_cast<void **>(top);
    *--sp = user_arg;
    *--sp = tcb;
    *--sp = entry;
    *stack = static_cast<void *>(sp);
    return 0;
}

int sys_clone(void *tcb, pid_t *pid_out, void *stack) {
    int64_t ret;
    asm volatile("syscall"
                 : "=a"(ret)
                 : "a"(SYS_CLONE),
                   "D"(reinterpret_cast<uint64_t>(&__mlibc_thread_entry)),
                   "S"(reinterpret_cast<uint64_t>(stack)),
                   "d"(reinterpret_cast<uint64_t>(tcb))
                 : "rcx", "r11", "memory");
    if (ret < 0) {
        return static_cast<int>(-ret);
    }
    if (pid_out) {
        *pid_out = static_cast<pid_t>(ret);
    }
    return 0;
}

[[noreturn]] void sys_thread_exit() {
    asm volatile("syscall" : : "a"(SYS_THREAD_EXIT) : "rcx", "r11", "memory");
    __builtin_unreachable();
}

pid_t sys_gettid() {
    int64_t ret;
    asm volatile("syscall" : "=a"(ret) : "a"(SYS_GETTID) : "rcx", "r11", "memory");
    return static_cast<pid_t>(ret);
}

} // namespace mlibc
