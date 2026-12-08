EagleOS v0.9.0-9.1A — mlibc Kernel ABI & x86_64-eagleos Cross-Toolchain
==================================================================
Key features active right now:
  • IA32_FS_BASE Thread-Local Storage (SYS_TCB_SET) across sleep & fork
  • CMOS RTC wall clock & monotonic clock (SYS_CLOCK_GETTIME, /bin/date)
  • fstat, fcntl (F_DUPFD, F_GETFD/F_SETFD, O_CLOEXEC on execve), getdents
  • SYS_UNAME, SYS_ACCESS, SYS_ISATTY, SYS_GETUID/GID, file-backed mmap, mprotect
  • Automatic resolution: native UEFI GOP on laptops, 800x600 EDID in QEMU
  • Complete sysdeps/eagleos/ + automated Binutils 2.43.1 + GCC 14.4.0 + mlibc 5.0.0 scripts

Try inside EagleOS:
  abitest
  date
  uname -a
  selftest
  forktest
