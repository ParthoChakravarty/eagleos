#ifndef EAGLEOS_SYSCALL_H
#define EAGLEOS_SYSCALL_H

#include <stdint.h>

#define SYS_EXIT      0ULL
#define SYS_READ      1ULL
#define SYS_WRITE     2ULL
#define SYS_OPEN      3ULL
#define SYS_CLOSE     4ULL
#define SYS_LSEEK     5ULL
#define SYS_STAT      6ULL
#define SYS_READDIR   7ULL
#define SYS_MKDIR     8ULL
#define SYS_UNLINK    9ULL
#define SYS_RMDIR     10ULL
#define SYS_GETCWD    11ULL
#define SYS_CHDIR     12ULL
#define SYS_GETPID    13ULL
#define SYS_SLEEP_MS  14ULL
#define SYS_SPAWN     15ULL
#define SYS_WAITPID   16ULL
#define SYS_UPTIME_MS 17ULL
#define SYS_DUP       18ULL
#define SYS_DUP2      19ULL
#define SYS_SYSCTL    20ULL

#define SYSCTL_REBOOT   1U
#define SYSCTL_HALT     2U
#define SYSCTL_PS       3U
#define SYSCTL_MEMINFO  4U
#define SYSCTL_HEAPINFO 5U
#define SYSCTL_APICINFO 6U
#define SYSCTL_CPUINFO  7U
#define SYSCTL_SELFTEST 8U
#define SYSCTL_VERSION  9U
#define SYSCTL_ALLOC    10U

#define EAGLEOS_NAME_MAX 63U
#define EAGLEOS_PATH_MAX 256U

#define EAGLEOS_O_RDONLY  0x0000U
#define EAGLEOS_O_WRONLY  0x0001U
#define EAGLEOS_O_RDWR    0x0002U
#define EAGLEOS_O_CREAT   0x0040U
#define EAGLEOS_O_EXCL    0x0080U
#define EAGLEOS_O_TRUNC   0x0200U
#define EAGLEOS_O_APPEND  0x0400U

#define EAGLEOS_SEEK_SET  0
#define EAGLEOS_SEEK_CUR  1
#define EAGLEOS_SEEK_END  2

#define EAGLEOS_TYPE_FILE    1U
#define EAGLEOS_TYPE_DIR     2U
#define EAGLEOS_TYPE_CHARDEV 3U

struct eagleos_stat {
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_type;
    uint64_t st_size;
    uint32_t st_nlink;
    uint32_t reserved;
};

struct eagleos_dirent {
    uint64_t ino;
    uint32_t type;
    uint32_t mode;
    uint64_t size;
    char name[EAGLEOS_NAME_MAX + 1U];
};

#ifdef EAGLEOS_KERNEL
#include <stdbool.h>

struct syscall_frame {
    uint64_t rax, r9, r8, r10, rdx, rsi, rdi;
    uint64_t r15, r14, r13, r12, rbx, rbp;
    uint64_t r11, rcx, user_rsp;
};

void syscall_init(void);
void syscall_set_kernel_stack(uint64_t kernel_rsp);
int64_t syscall_dispatch(struct syscall_frame *frame);
#endif

#endif
