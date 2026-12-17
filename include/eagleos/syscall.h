#ifndef EAGLEOS_SYSCALL_H
#define EAGLEOS_SYSCALL_H

#include <stdint.h>

/* Native EagleOS v0.11.0 x86-64 SYSCALL numbers (Path A: POSIX + mlibc). */
#define SYS_EXIT          0ULL
#define SYS_READ          1ULL
#define SYS_WRITE         2ULL
#define SYS_OPEN          3ULL
#define SYS_CLOSE         4ULL
#define SYS_LSEEK         5ULL
#define SYS_STAT          6ULL
#define SYS_READDIR       7ULL
#define SYS_MKDIR         8ULL
#define SYS_UNLINK        9ULL
#define SYS_RMDIR         10ULL
#define SYS_GETCWD        11ULL
#define SYS_CHDIR         12ULL
#define SYS_GETPID        13ULL
#define SYS_SLEEP_MS      14ULL
#define SYS_SPAWN         15ULL
#define SYS_WAITPID       16ULL
#define SYS_UPTIME_MS     17ULL
#define SYS_DUP           18ULL
#define SYS_DUP2          19ULL
#define SYS_SYSCTL        20ULL
#define SYS_FORK          21ULL
#define SYS_EXECVE        22ULL
#define SYS_PIPE          23ULL
#define SYS_BRK           24ULL
#define SYS_MMAP          25ULL
#define SYS_MUNMAP        26ULL
#define SYS_KILL          27ULL
#define SYS_SIGACTION     28ULL
#define SYS_IOCTL         29ULL
#define SYS_GETPPID       30ULL
#define SYS_LINK          31ULL
#define SYS_TCB_SET       32ULL
#define SYS_FSTAT         33ULL
#define SYS_FCNTL         34ULL
#define SYS_CLOCK_GETTIME 35ULL
#define SYS_GETDENTS      36ULL
#define SYS_UNAME         37ULL
#define SYS_GETUID        38ULL
#define SYS_GETEUID       39ULL
#define SYS_GETGID        40ULL
#define SYS_GETEGID       41ULL
#define SYS_ACCESS        42ULL
#define SYS_ISATTY        43ULL
#define SYS_MPROTECT      44ULL
#define SYS_FTRUNCATE     45ULL
#define SYS_RENAME        46ULL
#define SYS_OPENAT        47ULL
#define SYS_FSTATAT       48ULL
#define SYS_MKDIRAT       49ULL
#define SYS_UNLINKAT      50ULL
#define SYS_FACCESSAT     51ULL
#define SYS_RENAMEAT      52ULL
#define SYS_SIGPROCMASK   53ULL
#define SYS_SETPGID       54ULL
#define SYS_GETPGID       55ULL
#define SYS_CLONE         56ULL
#define SYS_THREAD_EXIT   57ULL
#define SYS_GETTID        58ULL
#define SYS_FUTEX_WAIT    59ULL
#define SYS_FUTEX_WAKE    60ULL
#define SYS_SOCKET        61ULL
#define SYS_BIND          62ULL
#define SYS_LISTEN        63ULL
#define SYS_ACCEPT        64ULL
#define SYS_CONNECT       65ULL
#define SYS_SOCKETPAIR    66ULL
#define SYS_SHUTDOWN      67ULL
#define SYS_POLL          68ULL
#define SYS_NET_INFO      69ULL
#define SYS_NET_CONFIG    70ULL
#define SYS_NET_PING      71ULL
#define SYS_SENDTO        72ULL
#define SYS_RECVFROM      73ULL
#define SYS_GETSOCKNAME   74ULL
#define SYS_GETPEERNAME   75ULL
#define SYS_SETSOCKOPT    76ULL
#define SYS_GETSOCKOPT    77ULL
#define SYS_UMOUNT        78ULL
#define SYS_GETRANDOM     79ULL
#define SYS_CLOCK_SETTIME 80ULL

#define VFS_UMOUNT_FORCE  1U

/* SYS_SYSCTL subcommands */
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
#define SYSCTL_PCIINFO  11U
#define SYSCTL_MOUNTS   12U
#define SYSCTL_NETINFO  13U
#define SYSCTL_POWEROFF 14U
#define SYSCTL_I2CINFO  15U
#define SYSCTL_USBINFO  16U
#define SYSCTL_LSBLK    17U
#define SYSCTL_AUDIOINFO 18U
#define SYSCTL_POWERINFO 19U
#define SYSCTL_NVMEINFO  20U

/* Standard POSIX signals */
#define SIGHUP   1
#define SIGINT   2
#define SIGQUIT  3
#define SIGILL   4
#define SIGFPE   8
#define SIGKILL  9
#define SIGSEGV  11
#define SIGPIPE  13
#define SIGTERM  15
#define SIGCHLD  17
#define SIGCONT  18
#define SIGSTOP  19
#define SIGTSTP  20
#define SIGWINCH 28

/* sigprocmask how values (matches Linux/mlibc ABI) */
#define EAGLEOS_SIG_BLOCK   0
#define EAGLEOS_SIG_UNBLOCK 1
#define EAGLEOS_SIG_SETMASK 2

#ifndef SIG_DFL
#define SIG_DFL  0ULL
#endif
#ifndef SIG_IGN
#define SIG_IGN  1ULL
#endif

/* mmap protection & flags */
#define EAGLEOS_PROT_NONE     0x0U
#define EAGLEOS_PROT_READ     0x1U
#define EAGLEOS_PROT_WRITE    0x2U
#define EAGLEOS_PROT_EXEC     0x4U

#define EAGLEOS_MAP_SHARED    0x01U
#define EAGLEOS_MAP_PRIVATE   0x02U
#define EAGLEOS_MAP_FIXED     0x10U
#define EAGLEOS_MAP_ANONYMOUS 0x20U

/* waitpid flags */
#define EAGLEOS_WNOHANG 1U

/* clock_gettime IDs */
#define EAGLEOS_CLOCK_REALTIME  0
#define EAGLEOS_CLOCK_MONOTONIC 1

struct eagleos_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct eagleos_utsname {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
};

/* fcntl commands & flags */
#define EAGLEOS_F_DUPFD         0
#define EAGLEOS_F_GETFD         1
#define EAGLEOS_F_SETFD         2
#define EAGLEOS_F_GETFL         3
#define EAGLEOS_F_SETFL         4
#define EAGLEOS_F_DUPFD_CLOEXEC 1030
#define EAGLEOS_FD_CLOEXEC      1U

/* access() modes */
#define EAGLEOS_F_OK 0
#define EAGLEOS_X_OK 1
#define EAGLEOS_W_OK 2
#define EAGLEOS_R_OK 4

/* TTY / PTY / termios ioctls (Linux-compatible numbers) */
#define EAGLEOS_TCGETS      0x5401U
#define EAGLEOS_TCSETS      0x5402U
#define EAGLEOS_TCSETSW     0x5403U
#define EAGLEOS_TCSETSF     0x5404U
#define EAGLEOS_TIOCSCTTY   0x540EU
#define EAGLEOS_TIOCGPGRP   0x540FU
#define EAGLEOS_TIOCSPGRP   0x5410U
#define EAGLEOS_TIOCGWINSZ  0x5413U
#define EAGLEOS_TIOCSWINSZ  0x5414U
#define EAGLEOS_TIOCGPTN    0x80045430U
#define EAGLEOS_TIOCSPTLCK  0x40045431U

#define EAGLEOS_ISIG        0x0001U
#define EAGLEOS_ICANON      0x0002U
#define EAGLEOS_ECHO        0x0008U

/* Optional c_oflag / c_iflag bits (when EAGLEOS_TERMIOS_EXT bit is set) */
#define EAGLEOS_OPOST       0x0001U
#define EAGLEOS_ONLCR       0x0004U
#define EAGLEOS_ICRNL       0x0100U
#define EAGLEOS_TERMIOS_EXT (1U << 16)

struct eagleos_termios {
    uint32_t c_lflag;
    uint32_t c_oflag;
    uint32_t c_iflag;
    uint32_t c_cc_vtime_vmin; /* [7:0]=VMIN, [15:8]=VTIME (0.1s), [16]=EAGLEOS_TERMIOS_EXT */
};

struct eagleos_winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

/* Stable VFS ABI constants */
#define EAGLEOS_NAME_MAX 63U
#define EAGLEOS_PATH_MAX 256U

#define EAGLEOS_O_RDONLY    0x0000U
#define EAGLEOS_O_WRONLY    0x0001U
#define EAGLEOS_O_RDWR      0x0002U
#define EAGLEOS_O_CREAT     0x0040U
#define EAGLEOS_O_EXCL      0x0080U
#define EAGLEOS_O_TRUNC     0x0200U
#define EAGLEOS_O_APPEND    0x0400U
#define EAGLEOS_O_NONBLOCK  0x0800U
#define EAGLEOS_O_DIRECTORY 0x10000U
#define EAGLEOS_O_CLOEXEC   0x80000U

/* *at() constants (matches Linux/mlibc ABI) */
#define EAGLEOS_AT_FDCWD            (-100)
#define EAGLEOS_AT_SYMLINK_NOFOLLOW 0x100U
#define EAGLEOS_AT_REMOVEDIR        0x200U
#define EAGLEOS_AT_EACCESS          0x200U
#define EAGLEOS_AT_SYMLINK_FOLLOW   0x400U
#define EAGLEOS_AT_EMPTY_PATH       0x1000U

#define EAGLEOS_SEEK_SET  0
#define EAGLEOS_SEEK_CUR  1
#define EAGLEOS_SEEK_END  2

#define EAGLEOS_TYPE_FILE    1U
#define EAGLEOS_TYPE_DIR     2U
#define EAGLEOS_TYPE_CHARDEV 3U
#define EAGLEOS_TYPE_PIPE    4U
#define EAGLEOS_TYPE_SOCKET  5U

/* Socket & poll ABI constants (matches Linux/mlibc ABI) */
#define EAGLEOS_AF_UNIX        1
#define EAGLEOS_AF_INET        2
#define EAGLEOS_SOCK_STREAM    1
#define EAGLEOS_SOCK_DGRAM     2
#define EAGLEOS_IPPROTO_TCP    6
#define EAGLEOS_IPPROTO_UDP    17
#define EAGLEOS_MSG_PEEK       0x0002U
#define EAGLEOS_MSG_DONTWAIT   0x0040U
#define EAGLEOS_SOL_SOCKET     1
#define EAGLEOS_SO_REUSEADDR   2
#define EAGLEOS_SO_ERROR       4
#define EAGLEOS_SO_BROADCAST   6
#define EAGLEOS_SO_RCVTIMEO    20
#define EAGLEOS_SO_SNDTIMEO    21
#define EAGLEOS_SOCK_NONBLOCK  0x00000800U
#define EAGLEOS_SOCK_CLOEXEC   0x00080000U
#define EAGLEOS_SHUT_RD        0
#define EAGLEOS_SHUT_WR        1
#define EAGLEOS_SHUT_RDWR      2

#define EAGLEOS_POLLIN         0x0001
#define EAGLEOS_POLLOUT        0x0004
#define EAGLEOS_POLLERR        0x0008
#define EAGLEOS_POLLHUP        0x0010
#define EAGLEOS_POLLNVAL       0x0020

struct eagleos_sockaddr_un {
    uint16_t sun_family;
    char sun_path[108];
};

struct eagleos_sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;   /* Network byte order */
    uint32_t sin_addr;   /* Network byte order */
    uint8_t sin_zero[8];
};

struct eagleos_timeval {
    int64_t tv_sec;
    int64_t tv_usec;
};

struct eagleos_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

struct eagleos_stat {
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_type;
    uint64_t st_size;
    uint32_t st_nlink;
    uint32_t st_mtime_sec;
};

struct eagleos_dirent {
    uint64_t ino;
    uint32_t type;
    uint32_t mode;
    uint64_t size;
    char name[EAGLEOS_NAME_MAX + 1U];
};

/* Phase 10.1 Network control & ICMP ping ABI */
#define EAGLEOS_NET_FLAG_UP      0x0001U
#define EAGLEOS_NET_FLAG_LINK    0x0002U

struct eagleos_net_info {
    char name[16];
    uint8_t mac[6];
    uint16_t mtu;
    uint32_t flags;
    uint32_t ip;       /* Host byte order: (a<<24)|(b<<16)|(c<<8)|d */
    uint32_t netmask;
    uint32_t gateway;
    uint64_t tx_packets;
    uint64_t rx_packets;
    uint64_t tx_bytes;
    uint64_t rx_bytes;
    uint64_t tx_errors;
    uint64_t rx_errors;
};

#define EAGLEOS_NET_CFG_IP      0x0001U
#define EAGLEOS_NET_CFG_MASK    0x0002U
#define EAGLEOS_NET_CFG_GW      0x0004U
#define EAGLEOS_NET_CFG_UP      0x0008U

struct eagleos_net_config {
    char name[16];
    uint32_t set_mask;
    uint32_t ip;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t up;
};

struct eagleos_ping_req {
    uint32_t dst_ip;      /* In: host byte order */
    uint16_t seq;         /* In: ICMP sequence number */
    uint16_t reserved;
    uint32_t timeout_ms;  /* In: timeout in ms (capped at 10000) */
    uint32_t reply_ip;    /* Out: responder IPv4 (host byte order) */
    uint32_t rtt_ms;      /* Out: round-trip time in ms */
    uint16_t reply_bytes; /* Out: ICMP bytes received */
    uint8_t reply_ttl;    /* Out: IPv4 TTL of reply */
    uint8_t pad;
};


/* Phase 11.1 Framebuffer (/dev/fb0) ioctls & metadata ABI */
#define EAGLEOS_FBIOGET_INFO 0x4601U
#define EAGLEOS_FBIOSET_MODE 0x4602U /* arg: uint32_t (0 = text console, 1 = graphics) */

struct eagleos_fb_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;          /* bytes per scanline */
    uint32_t bpp;            /* bits per pixel (32) */
    uint32_t size;           /* total framebuffer bytes (pitch * height) */
    uint8_t  red_shift;
    uint8_t  red_size;
    uint8_t  green_shift;
    uint8_t  green_size;
    uint8_t  blue_shift;
    uint8_t  blue_size;
    uint16_t reserved;
};

/* Phase 11.1 Raw Input (/dev/input/mouse0 & /dev/input/kbd0) ABI */
#define EAGLEOS_MOUSE_BTN_LEFT   (1U << 0)
#define EAGLEOS_MOUSE_BTN_RIGHT  (1U << 1)
#define EAGLEOS_MOUSE_BTN_MIDDLE (1U << 2)

struct eagleos_mouse_event {
    int16_t  dx;             /* relative X (+right) */
    int16_t  dy;             /* relative Y (+down, screen coordinates) */
    int8_t   dz;             /* scroll wheel delta (+up, -down) */
    uint8_t  buttons;        /* bit0=left, bit1=right, bit2=middle */
    uint16_t reserved;
    uint64_t timestamp_ms;
};


/* Touchpad runtime configuration ioctls on /dev/input/mouse0 */
#define EAGLEOS_TP_GET_CFG 0x4D01U
#define EAGLEOS_TP_SET_CFG 0x4D02U

struct eagleos_touchpad_cfg {
    uint8_t speed_level;     /* 0 = Slow, 1 = Normal (default), 2 = Fast */
    uint8_t tap_to_click;    /* 0 = Off, 1 = On (default) */
    uint8_t double_tap_drag; /* 0 = Off, 1 = On (default) */
    uint8_t natural_scroll;  /* 0 = Standard (default), 1 = Natural/Inverted */
};


/* Intel HDA Audio ioctls on /dev/audio */
#define EAGLEOS_AUDIO_GET_INFO 0x4101U
#define EAGLEOS_AUDIO_SET_VOL  0x4102U
#define EAGLEOS_AUDIO_DRAIN    0x4103U
#define EAGLEOS_AUDIO_FLUSH    0x4104U

#define EAGLEOS_AUDIO_ROUTE_AUTO     0U
#define EAGLEOS_AUDIO_ROUTE_SPEAKER  1U
#define EAGLEOS_AUDIO_ROUTE_HP       2U
#define EAGLEOS_AUDIO_ROUTE_BOTH     3U

struct eagleos_audio_info {
    uint8_t  online;
    uint8_t  volume;         /* 0..100 */
    uint8_t  muted;          /* 0 or 1 */
    uint8_t  route_mode;     /* EAGLEOS_AUDIO_ROUTE_* */
    uint8_t  hp_plugged;     /* 1 if headphone jack presence detected */
    uint8_t  codec_addr;
    uint8_t  spk_pin;
    uint8_t  hp_pin;
    uint32_t sample_rate;    /* 48000 */
    uint16_t channels;       /* 2 */
    uint16_t bits_per_sample;/* 16 */
    uint32_t codec_vendor;   /* e.g., 0x10EC0256 (Realtek ALC3246) */
    uint32_t pci_id;         /* (vendor << 16) | device */
    uint64_t bytes_written;
};

struct eagleos_audio_vol {
    uint8_t volume;          /* 0..100 */
    uint8_t muted;           /* 0 or 1 */
    uint8_t route_mode;      /* 0=Auto, 1=Speaker, 2=HP, 3=Both, 0xFF=keep */
    uint8_t reserved;
};

#define EAGLEOS_KEY_STATE_RELEASE 0U
#define EAGLEOS_KEY_STATE_PRESS   1U

#define EAGLEOS_MOD_SHIFT (1U << 0)
#define EAGLEOS_MOD_CTRL  (1U << 1)
#define EAGLEOS_MOD_ALT   (1U << 2)
#define EAGLEOS_MOD_CAPS  (1U << 3)

struct eagleos_key_event {
    uint16_t scancode;       /* PS/2 Set 1 scancode (0x100 | code for E0 extended) */
    uint8_t  state;          /* EAGLEOS_KEY_STATE_RELEASE / PRESS */
    uint8_t  modifiers;      /* EAGLEOS_MOD_* bitmask */
    uint32_t codepoint;      /* ASCII/Unicode char or 0 for non-printable */
    uint64_t timestamp_ms;
};

#ifdef EAGLEOS_KERNEL
#include <stdbool.h>

struct syscall_frame {
    uint64_t rax, r9, r8, r10, rdx, rsi, rdi;
    uint64_t r15, r14, r13, r12, rbx, rbp;
    uint64_t r11, rcx, user_rsp;
};

void syscall_init(void);
void syscall_init_cpu(void);
void syscall_set_kernel_stack(uint64_t kernel_rsp);
int64_t syscall_dispatch(struct syscall_frame *frame);
#endif

#endif
