# EagleOS Roadmap (Path A: Native POSIX.1-2024 Kernel + mlibc + Hybrid .app Desktop)

EagleOS follows **Path A**: an independent x86-64 Unix-like kernel with a clean
POSIX-oriented syscall boundary, paired with **mlibc** (via `sysdeps/eagleos`)
and an `x86_64-eagleos` GCC/Binutils cross-toolchain so portable Linux and BSD
open-source software compiles cleanly for EagleOS.

---

## Completed & Current Milestones

- **v0.1.0 – v0.5.0** — Limine boot, GDT/TSS/IDT, LAPIC/IOAPIC, spinlocks, 4-level VMM, kernel heap, preemptive scheduler, VFS/RAMFS/initramfs, Ring 3 isolation, `SYSCALL`/`SYSRET`/`SWAPGS`, ELF64 loader (`AT_EXECFN`), initial `/bin/*` userland.
- **v0.6.0** — PID 1 `/bin/init`, `fork()` + CoW paging, `execve()`, `pipe()`, `brk()`/`malloc()`, `mmap()`/`munmap()`, `FXSAVE`/`FXRSTOR`, POSIX signals, TTY `termios`/`winsize`, full-screen dark-slate UTF-8 anti-aliased console (`make font` supports Fira Code), upgraded `/bin/sh`.
- **v0.7.0** — PCI enumeration (`pci`/`lspci`), `VirtIO-blk` (`/dev/vda`), VFS mount table (`/` RAMFS, `/dev` devfs, `/mnt` `ext2`), full read/write `ext2` with POSIX hardlinks (`/bin/ln`, verified with `e2fsck -fn`), RAM shadow backbuffer for instant bare-metal scrolling.
- **v0.8.0 (`mlibc` Kernel ABI & `x86_64-eagleos` Cross-Toolchain)**:
  - Per-thread Thread-Local Storage (`SYS_TCB_SET` saving/restoring `IA32_FS_BASE` across context switches and `fork()`).
  - CMOS RTC driver (`kernel/drivers/rtc.c`) powering `SYS_CLOCK_GETTIME` (`CLOCK_REALTIME` & `CLOCK_MONOTONIC`) and `/bin/date`.
  - Full `mlibc` POSIX ABI extensions: `SYS_FSTAT`, `SYS_FCNTL` (`F_DUPFD`, `F_DUPFD_CLOEXEC`, `F_GETFD`/`F_SETFD`, `F_GETFL`/`F_SETFL`, `O_CLOEXEC` enforced in `execve`), `SYS_GETDENTS`, `SYS_UNAME`, `SYS_GETUID`/`GETEUID`/`GETGID`/`GETEGID`, `SYS_ACCESS`, `SYS_ISATTY`, `SYS_MPROTECT`, and 6-argument file-backed `SYS_MMAP`.
  - Automatic display resolution: `limine.conf` auto-detects native UEFI GOP (`1366x768` on laptops) while QEMU advertises `800x600` EDID with `zoom-to-fit=on`.
  - Complete `toolchain/mlibc-sysdeps/eagleos/` backend + automated `./toolchain/build-toolchain.sh` building Binutils 2.43.1, GCC 14.4.0 (`c,c++` + `libgcc`), static `mlibc` 5.0.0, and the standard C11 verification binary `userland/examples/mlibc_hello.c`.
  - Ring 3 `/bin/abitest` suite verifying all v0.8.0 kernel primitives.

- **v0.8.1 ( POSIX Userland Stabilization, `toybox`, & Split Storage)**:
  - Fixed `mlibc` startup via `LibraryGuard` in `sysdeps/eagleos/generic/entry.cpp` (`__mlibc_initLocale()`, `parse_exec_stack`, `set_startup_data` -> working `environ`/`getenv`/`env`).
  - Added `sys_sigaction`, `sys_sigprocmask`, `sys_umask`, `sys_readlink`/`sys_readlinkat`, and userspace `*at()` sysdeps (`sys_openat`, `sys_mkdirat`, `sys_unlinkat`, `sys_faccessat`, `sys_stat(fd_path)`).
  - Fixed pipe and `/dev/tty` seek semantics (`-ESPIPE` in `vfs_lseek()` / `SYS_LSEEK`), eliminating `mlibc` `io_seek()` flush warnings.
  - Shipped `/etc/localtime`, trimmed RAMFS by replacing duplicate `sbase` utilities with a 33-applet static `toybox` and stripped `mlibc_hello`, and moved heavy ports (`lua`, `awk`, `dash`, `kilo`, `tr`) to persistent `ext2` (`/mnt/bin`) with `PATH=/bin:/mnt/bin` execution and Tab completion.
  - Hardened `toolchain/build-toolchain.sh` (`--from=3`/`--from=5` auto-sync sysdeps + strip `mlibc_hello`) and added `scripts/reconfigure-toybox.sh`.

- **v0.9.0-9.1A ( Phase 9.1A: Process & File POSIX Core)**:
  - Clean 3-arg `SYS_EXECVE(path, argv, envp)` removing hardcoded kernel env defaults (owned by `/bin/init`, forwarded by `/bin/sh` and `mlibc`).
  - Raised `ELF_MAX_ARGS`/`ELF_MAX_ENVS` to `64`, user stack to 64 KiB, and `VFS_MAX_FDS` to `64`.
  - Implemented `SYS_FTRUNCATE` (`45`) with shrink + zero-fill extend on `ramfs` and `ext2` (including direct/indirect/double-indirect block reclamation).
  - Implemented `SYS_RENAME` (`46`) across VFS, `ramfs`, `ext2` (verified with `e2fsck -fn`), and `mlibc` (`sys_rename`/`sys_renameat`).
  - Added `scripts/setup-toolchain.sh` and sysroot-pinned `toolchain/build-toolchain.sh` wrappers.

- **v0.9.0-9.1B ( Phase 9.1B: Native `*at()`, `sigprocmask`, & Process-Group Job Control)**:
  - Implemented mount-crossing vnode `*at()` syscalls (`SYS_OPENAT`, `SYS_FSTATAT`, `SYS_MKDIRAT`, `SYS_UNLINKAT`, `SYS_FACCESSAT`, `SYS_RENAMEAT`) and retired `eagleos_fd_paths` from `mlibc`.
  - Implemented 64-bit kernel `SYS_SIGPROCMASK` (`53`) with deferred delivery on blocked signals and uncatchable `SIGKILL`/`SIGSTOP`.
  - Implemented `SYS_SETPGID` (`54`), `SYS_GETPGID` (`55`), process-group `SYS_KILL` (`0`, `-pgid`, `-1`, `sig=0`), pipeline process groups in `/bin/sh`, and foreground process-group `Ctrl+C` delivery in `console.c`.

- **v0.9.0-9.2 ( Phase 9.2: Dynamic Linking `ld.so`, PIE, `$ORIGIN` RPATH, & Relocatable GCC)**:
  - Upgraded `kernel/core/elf.c` to load `ET_DYN` (PIE at `0x400000`), `PT_INTERP` (`/lib/ld.so` at `0x40000000`), and emit `AT_BASE` in the auxiliary vector.
  - Enabled standalone `ld.so` + shared `libc.so` (`-Ddefault_library=both`, `MLIBC_MAP_DSO_SEGMENTS`, `MLIBC_MMAP_ALLOCATE_DSO`, RIP-relative `crt0.S`/`Scrt0.S`).
  - Upgraded `patch_gcc.py` and `build-toolchain.sh` to relocatable `SYSROOT="${PREFIX}/sysroot"`, `--enable-initfini-array`, `crtbeginS.o`/`crtendS.o`/`crtbeginT.o`, and `-dynamic-linker /lib/ld.so`.
  - Added dynamic PIE + `$ORIGIN` RPATH verification suite (`userland/examples/libdemo.c` + `userland/examples/mlibc_dyn.c`).

- **v0.9.0-9.3 ( Phase 9.3: `pthreads`, Futexes, `MAP_SHARED`, `AF_UNIX` Sockets, & `poll()`)**:
  - Refcounted shared `vmm_address_space` (`brk`/`mmap_next`) & `vfs_fd_table`, `pid` vs `tid` split, `SYS_CLONE`, `SYS_THREAD_EXIT`, `SYS_GETTID`, and physical-address-keyed `SYS_FUTEX_WAIT`/`SYS_FUTEX_WAKE` with timeout support.
  - Full `mlibc` `pthreads` backend (`thread_entry.S`, `thread.cpp`) supporting `pthread_create`, `pthread_join`, `pthread_mutex`, `pthread_cond`, and per-thread `__thread` TLS.
  - True `MAP_SHARED` (`VMM_FLAG_SHARED` preserved across CoW `fork()`), `AF_UNIX` `SOCK_STREAM` (`socket`, `bind`, `listen`, `accept`, `connect`, `socketpair`, `shutdown`), and `SYS_POLL` across pipes, sockets, and TTY.
  - Added dynamic verification apps `pthread_test` and `ipc_test` alongside expanded 13-suite `/bin/abitest`.

- **v0.9.0-9.4 ( Phase 9.4: SATA AHCI & `eagled` Declarative TOML Init)**:
  - Implemented PCI `01:06` SATA AHCI driver (`kernel/drivers/ahci.c`) with AHCI 1.3.1 BIOS/OS handoff, `IDENTIFY DEVICE`, 48-bit `READ/WRITE DMA EXT`, `/dev/sda` registration, automatic `ext2` discovery across VirtIO/AHCI, and `make run-ahci`.
  - Built declarative TOML PID 1 supervisor `/bin/eagled` (`/etc/eagled.toml`), `/run/eagled.sock` `AF_UNIX` control API, and `/bin/eaglectl` CLI with safe fallback to `/bin/init`.
  - Updated `toolchain/build-toolchain.sh` Step 5 to stage all `mlibc` stub `.so` libraries (`libpthread.so`, `libm.so`, `libdl.so`, `librt.so`, `libutil.so`, `libresolv.so`, `libssp.so`) alongside `ld.so` and `libc.so`.

- **v0.9.0 (Phase 9.5 Complete: Dynamic Ports, Native `tcc` Self-Hosting, & Release Polish)**:
  - Added reproducible dynamic `ports/` recipes (`ports/build-ports.sh`, `make ports`) building dynamic `toybox`, `lua`, `kilo`, `dash`, and Tiny C Compiler (`tcc`) + native C SDK (`/mnt/usr/{include,lib}`) on a 32 MiB persistent `ext2` disk image.
  - Upgraded `/bin/sleep` to POSIX seconds (fixing `eagled.toml` `heartbeat` supervision), raised initial user stack to 256 KiB (`ELF_USER_STACK_PAGES = 64`), fixed `eagled` stack usage (`static parsed[]`), preserved `PF_X` on shared `PT_LOAD` pages in `elf.c`, fixed QEMU AHCI port (`bus=ide.1`), and silenced `crtendS.o` linker notes with `-Wl,-z,noexecstack`.

---

- **v0.10.0-10.1 (Phase 10.1: `VirtIO-net` & L2/L3 Core)**:
  - Driver-agnostic `struct netdev` layer (`kernel/net/netdev.c`) with background `netrx` polling thread.
  - Legacy PCI `VirtIO-net` (`1AF4:1000`) driver (`kernel/drivers/virtio_net.c`) with 10-byte legacy header, 32-slot RX ring, and 16-slot TX ring.
  - Ethernet II (`eth.c`), 32-entry ARP cache + responder (`arp.c`), IPv4 + RFC 1071 checksums + loopback (`ipv4.c`), and ICMP Echo Request/Reply (`icmp.c`).
  - Network syscalls (`SYS_NET_INFO`, `SYS_NET_CONFIG`, `SYS_NET_PING`), `/bin/ifconfig`, `/bin/ping`, and expanded 14-suite `/bin/abitest`.

- **v0.10.0-10.2 (Phase 10.2: `AF_INET` Socket Dispatcher, Kernel UDP, DHCP, & DNS)**:
  - Unified `AF_UNIX` + `AF_INET` socket router (`kernel/net/socket.c`) and syscalls `SYS_SENDTO` (`72`), `SYS_RECVFROM` (`73`), `SYS_GETSOCKNAME` (`74`), `SYS_GETPEERNAME` (`75`), `SYS_SETSOCKOPT` (`76`), `SYS_GETSOCKOPT` (`77`).
  - Kernel UDP (`kernel/net/udp.c`) with RFC 768 checksums, ephemeral port allocator, broadcast TX/RX (`SO_BROADCAST`), receive timeouts (`SO_RCVTIMEO`), and `SYS_POLL` integration.
  - Full `mlibc` `AF_INET` socket sysdeps (`sys_sendto`, `sys_recvfrom`, `sys_msg_send`, `sys_msg_recv`, `sys_sockname`, `sys_peername`, `sys_setsockopt`, `sys_getsockopt`) enabling standard POSIX `getaddrinfo()`.
  - User-space `/bin/dhcpc` (managed by `eagled` PID 1, replacing hardcoded `eth0` IPs and generating `/etc/resolv.conf`), `/bin/nslookup`, `/mnt/bin/udp_test`, and 15-suite `/bin/abitest`.
  - Fixed PID 1 assignment (spawn `eagled` before `netrx` kernel thread) and guarded `SIG_DFL`/`SIG_IGN` in `syscall.h`.

- **v0.10.0-10.3 (Phase 10.3: Kernel TCP & HTTP/1.1 `/bin/fetch`)**:
  - Full `AF_INET` `SOCK_STREAM` TCP engine (`kernel/net/tcp.c`): RFC 793 state machine, pseudo-header checksums, 1460-byte MSS option, 32 KiB RX / 16 KiB TX rings, flow-control window updates, exponential backoff retransmit timer, `TIME_WAIT`/orphan reaping, `RST` (`ECONNREFUSED`/`ECONNRESET`), and `SYS_POLL` integration.
  - Lock-free TX design (no spinlocks held across `ipv4_send()`) ensuring deadlock-free synchronous loopback TCP alongside QEMU SLIRP WAN transfers.
  - Dynamic `/bin/fetch` HTTP/1.1 client (`Content-Length`, `Transfer-Encoding: chunked`, `Connection: close`, 301/302 redirects, `-o` file save).
  - Added `/mnt/bin/tcp_test` (>4x MSS stream verification) and 16-suite `/bin/abitest`, plus zero-warning cleanup of `generic.cpp` and `nslookup.c`.

- **v0.10.0-10.4 (Phase 10.4: Native `pkg` Package Manager & `.pkg` Format)**:
  - Implemented `/bin/pkg` (`userland/pkg/pkg.c`) supporting `.pkg` (uncompressed USTAR with mandatory entry #1 `PKGINFO`, strict `format`/`os`/`arch` validation, and fail-closed rejection of macOS `xar!`, FreeBSD Zstd/XZ, and path traversal).
  - Unified backend for CLI tools (`/mnt/bin` + `/mnt/var/lib/pkg/installed/`) and self-contained `.app` bundles (`/mnt/Applications/<Name>.app/PKGINFO` as live source of truth with zero stale-DB drift on manual deletion).
  - Full consumer workflow (`pkg update`, `pkg search`, `pkg info`, `pkg list`, `pkg verify`, `pkg install` with recursive dependencies, `pkg remove`, `pkg run`) plus developer workflow (`pkg init` guided wizard, `pkg init --template` blank valid TOML, and native `pkg build` with ELF64/x86-64 verification).
  - Added `/etc/pkg.conf`, sample `HelloApp.app` (`userland/examples/helloapp.c`), and `scripts/build-repo.sh` (`make repo`) packaging real ports into `build/repo/`.

- **v0.10.0 (Phase 10.5 Complete: Intel `e1000e`, ACPI `shutdown`, & v0.10.0 Release)**:
  - Dedicated Intel `e1000e` Ethernet driver (`kernel/drivers/e1000e.c`) supporting QEMU `82574L` (`8086:10D3` via `make run-e1000e`) and PCH `I219-LM`/`I219-V` (`8086:15D7`/`15D8`/`15B7`/`15B8` with pre-reset `RAL0`/`RAH0` MAC preservation and `EXTCNF_CTRL.SWFLAG`-safe MAC reset).
  - ACPI FADT (`FACP`) + DSDT `\_S5` parser (`kernel/drivers/acpi.c`) with QEMU `q35` `0x604` fallback powering `SYSCTL_POWEROFF` (`14`), `/bin/sh` `shutdown`/`poweroff`, and graceful `eagled` service teardown (`eaglectl poweroff` / `shutdown`).
  - Baked in POSIX cooked TTY mode (`EAGLEOS_ISIG | EAGLEOS_ICANON | EAGLEOS_ECHO` with canonical Backspace & `Ctrl+D` EOF in `console.c`/`sh.c`), fixed `pkg` `rm_rf()` directory-snapshot deletion (`PKGINFO` deleted last), widened `pkg list` columns, and fixed `scripts/build-repo.sh`.

- **v0.10.1 (`pkg` Multi-Remove, Reverse-Dep Guard, & Bare-Metal `I219-LM` Verification)**:
  - Added multi-package `pkg remove [--force] <name1> [name2 ...]` with reverse-dependency checking across the remaining installed set (blocks removing a required dependency unless `--force` is passed or its dependents are removed in the same command).
  - Added `pkg upgrade [--force] [name | file.pkg ...]` with numeric semver comparison (`cmp_semver`), stale-file pruning on CLI upgrades, atomic backup/swap + rollback on `.app` bundle upgrades, and `upgradable` status in `pkg search`.
  - Added `DEMO_VER` version bump support to `scripts/build-repo.sh` (`DEMO_VER=1.1.0 make repo`) for one-command live upgrade testing.

- **v0.11.0-11.1 (Phase 11.1: Kernel Graphics `/dev/fb0`, PS/2 Mouse, Raw Input, & Bare-Metal Baseline)**:
  - Baked in bare-metal fixes verified on Intel `I219-LM` (`8086:15D7`): PCI `D3hot -> D0` wake, `ich8lan`-safe DMA quiesce + MAC reset, LAPIC PIT Channel 2 rising-edge & 200 ms timeout cap, and Limine `-v` / `noe1000e` boot menu without duplicate COM1 serial echo.
  - Added `VMM_FLAG_DEVICE` (`1ULL << 11`) so `MAP_SHARED` `/dev/fb0` VRAM mappings survive `fork()`, `munmap()`, and process exit without touching PMM refcounts.
  - Added `/dev/fb0` (`EAGLEOS_FBIOGET_INFO`, `EAGLEOS_FBIOSET_MODE`, `mmap`), crash-safe `console_set_graphics_mode()` with automatic text-console backbuffer restore on process exit/panic, shared i8042 PS/2 IntelliMouse (`IRQ12`) + raw keyboard drivers (`/dev/input/mouse0`, `/dev/input/kbd0`), `O_NONBLOCK` -> `-EAGAIN` on pollable chardevs, and non-spinning `SYS_POLL` wakeup.
  - Shipped interactive Ring 3 `/bin/fbdemo` (draggable alpha-blended telemetry window, paint pad, scroll-wheel brush, arrow cursor sprite) and expanded `/bin/abitest` to **17 suites**.

- **v0.11.0-11.2 (Phase 11.2: Cross-Process `/dev/shm` & User-Space Compositor `/bin/eagledm`)**:
  - Implemented PMM-page-backed `shmfs` (`kernel/fs/shmfs.c`) mounted at `/dev/shm` with true cross-process zero-copy `MAP_SHARED` physical page mapping in `process_mmap()`, verified by **Suite #18** in `/bin/abitest`.
  - Built the Ring 3 compositor and desktop shell **`/bin/eagledm`** over `/run/eagle-wm.sock` (`include/eagleos/wm.h` 128-byte IPC frames) + `/dev/shm/wm_<id>` zero-copy client surfaces: translucent dark-slate Top Panel (System Menu with `eagled` Reboot/Shutdown, focused-app Global Menu bar, live RTC clock), floating Bottom Dock (built-in launchers + auto-discovered `/mnt/Applications/*.app` bundles + minimized window tiles), Z-order/focus/drag/minimize/close chrome, and crisp 9×18 anti-aliased text (`include/eagleos/font_aa.h`).
  - Shipped two separate-process GUI clients (**`/bin/sysmon`** live kernel/NIC telemetry + **`/bin/guihello`** interactive paint & keyboard-focus studio) and `eagledm --demo` launcher.

- **v0.11.0-11.3 (Phase 11.3: Dirty-Rect Compositor, `/lib/libeagleui.so`, & Runtime TrueType Typography)**:
  - Upgraded **`/bin/eagledm`** with pre-rendered wallpaper caching and **dirty-rectangle compositing** (cursor moves, window drags, 1 Hz RTC clock updates, and client `WM_MSG_DAMAGE` boxes only redraw and copy changed scanline segments to VRAM).
  - Built the shared GUI toolkit **`/lib/libeagleui.so`** (`include/eagleos/ui.h`, `userland/libeagleui/ttf.c`, `eagleui.c`) with a self-contained pure-C runtime TrueType (`.ttf`) outline rasterizer (4×4 supersampled non-zero winding AA, simple & compound glyphs, 256-slot LRU glyph cache, and built-in 9×18 AA fallback), clipped 2D rounded-rect primitives, and reusable Dark Slate widgets (`ui_card`, `ui_button`, `ui_progressbar`, `ui_textbox`, `ui_scrollbox`).
  - Bundled `LiberationSans-Regular.ttf` and `LiberationMono-Regular.ttf` in `/usr/share/fonts/` (available even on RAMFS-only bare-metal USB boots) and added optional `ports/freetype.sh`.
  - Refactored `eagledm`, `sysmon`, and `guihello` to link dynamically against `-leagleui` (eliminating per-app font/widget duplication) and added **`/bin/fontview`** (multi-size TrueType & widget showcase).

- **v0.11.0 (Phase 11.4: `Terminal.app`, `Files.app`, GUI `HelloApp.app`, & Non-Blocking Desktop IPC)**:
  - Baked in non-blocking `AF_UNIX` (`F_SETFL`/`F_GETFL` `O_NONBLOCK` + 16 KiB `UNIX_RING_CAP`), non-blocking `VFS_TYPE_PIPE` reads, `/bin/sh` EOF exit on closed pipes, `eagledm` non-blocking atomic TX queues (`POLLOUT`), and mouse/scroll burst coalescing in both `eagledm` and `libeagleui.so`.
  - Shipped **`Terminal.app`** (`userland/wm/terminal.c` -> `/mnt/Applications/Terminal.app` + `/bin/terminal`): interactive GUI terminal emulator running `/bin/sh` over pipes with ANSI SGR colors, cursor movement, arrow keys, Tab completion, `Ctrl+C`, and 240-line mouse-wheel scrollback.
  - Shipped **`Files.app`** (`userland/wm/files.c` -> `/mnt/Applications/Files.app` + `/bin/files`): native GUI file manager with quick navigation (`Up`, `/`, `/mnt`, `Apps`, `Trash`), sorted scrollable directory list, live text preview, double-click `.app` bundle launching, and `/mnt/.Trash` Move-to-Trash + Empty Trash.
  - Upgraded **`HelloApp.app`** (`userland/examples/helloapp.c`) into a hybrid native GUI + headless CLI `.app` bundle dynamically linked to `/lib/libeagleui.so`.

- **v0.11.1 (Windowing Ergonomics & macOS Visual Polish)**:
  - Added `WM_MSG_RESIZE` (`107U`) with zero-copy `/dev/shm/wm_<id>_<gen>` reallocation, live edge/corner window resizing, and true **Maximize / Restore** on the green traffic-light button.
  - Upgraded `libeagleui.so` with analytical anti-aliased rounded rectangles/outlines, fast 2-pass separable frosted-glass backdrop blur (`ui_blur_rect`), and **draggable scrollbar thumbs** + click-on-track + `PageUp`/`PageDown` support.
  - Redesigned `eagledm` with a dark mesh wallpaper, frosted-glass Top Panel, 10 px rounded windows with 3-layer shadows and hover traffic lights (`x`, `-`, `+`), and a frosted **Icon Dock** with custom vector squircle app icons, hover tooltips, and active-app indicator dots.
  - Upgraded **`Terminal.app`** (dynamic columns/rows on resize/maximize, draggable scrollbar, `PageUp`/`PageDown` scrollback) and **`Files.app`** (full `Up`/`Down`/`Enter`/`Backspace`/`PageUp`/`PageDown` keyboard navigation, responsive resize layout, and draggable scrollbar).

- **v0.12.0 (Native Bare-Metal Intel LPSS I2C & I2C-HID Precision Touchpad)**:
  - Added Intel LPSS + Synopsys DesignWare I2C master driver (`kernel/drivers/i2c_dw.c`) supporting Sunrise Point / Kaby Lake / Comet Lake / Tiger Lake LPSS controllers (`8086:9D60..9D65`, etc.) with PCI `D3hot -> D0` wake, LPSS reset/clock bring-up, 400 kHz Fast Mode, and FIFO-paced Write + Repeated-START + Read transfers.
  - Added ACPI DSDT/SSDT `I2cSerialBusV2` (`0x8E`) scanner (`kernel/drivers/acpi.c`), Microsoft I2C-HID v1.0 transport (`kernel/drivers/i2c_hid.c`), generic binary HID Report Descriptor parser (`kernel/drivers/hid_parser.c` verified directly against Dell ALPS `044E:120A`), and multi-touch gesture engine (`kernel/drivers/touchpad.c`: 1-finger cursor + tap-to-click, 2-finger smooth vertical scroll + 2-finger tap right-click, discrete PTP physical buttons + click-and-drag).
  - Added 100 Hz burst-draining `i2c-hid` kernel poller thread with automatic legacy PS/2 suppression once live I2C-HID packets arrive, `i2c` shell diagnostic command (`SYSCTL_I2CINFO`), and `noi2chid` Limine safe-boot option.

- **v0.12.1 (Bare-Metal Responsiveness, PAT Write-Combining, & Touchpad Gesture Stability)**:
  - Enabled x86-64 `IA32_PAT` Write-Combining (`WC`) on PAT1 (`kernel/mm/vmm.c`) so `/dev/fb0` VRAM blits run 10–30× faster on bare-metal Intel UEFI GOP framebuffers.
  - Replaced `cli` spinlocks in `kernel/drivers/i2c_dw.c` with an interrupt-friendly atomic bus lock and hot `IC_TAR`/`IC_ENABLE` fast path.
  - Upgraded `i2c_hid.c` + `touchpad.c`: 60–150 ms reset-sentinel drain, automatic PTP mode re-assertion on fallback `0x01` reports, stale-packet deduplication, 2-frame touchdown settle (eliminates tap jump), 80 ms post-scroll cooldown, `Scan Time` (`0x0D:0x56`) serial-frame pairing, and live raw-packet telemetry in `i2c`.
  - Upgraded `eagledm.c` to an 8-slot multi-rect dirty list with Dock hover-slot caching, and eliminated full-window TrueType repaints on idle mouse hover in `Terminal.app` and `Files.app`.

- **v0.12.2 (True IOAPIC Interrupt-Driven I2C-HID Precision Touchpad)**:
  - Replaced 100 Hz I2C-HID polling with true **hardware IOAPIC level-triggered threaded IRQs** (`ioapic_route_gsi`, `ioapic_set_gsi_mask`, IDT vector `48`, ACPI Extended Interrupt `0x89` scanner + Sunrise Point-LP `DELL081A:00` GSI `51` support, and dedicated `sched_wait_i2c_hid`/`sched_wake_i2c_hid`).
  - Top-half `i2c_hid_handle_irq()` masks GSI 51 (`IRQF_ONESHOT`) before LAPIC EOI and wakes the bottom-half thread instantly; bottom-half reads the exact 30-byte report and unmasks GSI 51—eliminating unsolicited I2C reads that stalled ALPS `044E:120A`.
  - Baked in the `sh.c` `i2c` builtin fix, fast perimeter-only `eagledm` window shadows, and 1-frame touchdown settle.

- **v0.12.3 (Desktop Ergonomics, Intellihide Dock, 8-Way Resize, Real RAMFS Trash, & `sysctl` Stdout)**:
  - Staged `/Applications/` (`Terminal.app`, `Files.app`, `SysMon.app`, `FontView.app`) inside `initramfs` alongside `diskfs/Applications/`, with automatic `/mnt/Applications` -> `/Applications` fallback in `Files.app` and `eagledm`.
  - Routed `kernel_sysctl()` diagnostics (`mem`, `cpu`, `ps`, `heap`, `apic`, `pci`, `i2c`, `mount`, `selftest`) to the caller's `stdout` (`fd 1`) via `vfs_write()`, so every system diagnostic prints directly inside `Terminal.app` and works with pipes.
  - Upgraded **`Files.app`** with real per-mount Trash (`/.Trash` on RAMFS and `/mnt/.Trash` on ext2), `.orig_<name>` origin tracking, **Restore** / **Delete** / **Empty Trash** actions, and system directory protection.
  - Upgraded **`eagledm`** with unified glitch-free traffic-light hover hit-testing, **8-way live window resizing** (all 4 edges + all 4 corners) with dedicated 16×16 resize cursor sprites (`↔`, `↕`, `↖↘`, `↗↙`), full-height Maximize, and an **Ubuntu-style Intellihide Dock** that hides when windows maximize or overlap and reveals when touching the bottom edge.
  - Refined **`kernel/drivers/touchpad.c`** with a fixed-point velocity acceleration curve (`1.0×` -> `2.25×`), 16-unit touchdown anchor deadzone, tap-to-click, double-tap-and-drag, and `ui_win_poll()` button-edge preservation in `libeagleui.so`.

- **v0.13.0-13.1 (Phase 13.1: USB 3.0 xHCI Core Controller & Device Enumeration)**:
  - Implemented the xHCI host controller driver (`include/eagleos/usb.h`, `kernel/drivers/xhci.c`) supporting PCI `0C:03:30` controllers (both `qemu-xhci` 32-byte contexts and Intel Sunrise Point-LP `8086:9d2f` 64-byte contexts).
  - Added `USBLEGSUP` BIOS→OS ownership handoff + SMI clearing, `Supported Protocol` (`ExtCap 0x02`) USB 2.0/3.0 port classification, `HCSPARAMS2` Scratchpad Buffer Array allocation, DCBAA/Command/Event rings, `NOOP` ring verification, Root Hub port reset, `Enable Slot` → `Address Device` → `GET_DESCRIPTOR` (Device, Configuration, Interface, Endpoint, UTF-16LE String) enumeration, and `Evaluate Context` EP0 max-packet update.
  - Added **`usb` / `lsusb`** shell diagnostic command (`SYSCTL_USBINFO`, works inside `Terminal.app`), **`noxhci`** Limine safe-boot entry, and **`make run-xhci`** QEMU test target (USB Keyboard + USB Mouse + USB Mass Storage).

- **v0.13.0-13.2 (Phase 13.2: USB HID Boot Keyboard & Mouse + Clean Chrome)**:
  - Extended `kernel/drivers/xhci.c` with `xhci_set_configuration()`, `xhci_open_int_in()` (`Configure Endpoint` + Interrupt-IN Normal TRB ring + lock-free cached Event Ring polling), and atomic controller serialization.
  - Implemented **`kernel/drivers/usb_hid.c`**: binds USB HID Boot Keyboards and Mice (`SET_CONFIGURATION`, `SET_PROTOCOL(Boot)`, `SET_IDLE(0)`), decodes USB Usage Page `0x07` keys + modifiers via `keyboard_inject_scancode()` into both console TTY and `/dev/input/kbd0`, and feeds relative mouse/wheel packets via `mouse_push_event()` into `/dev/input/mouse0`.
  - Merged requested fixes: removed flat perimeter shadows from `eagledm.c` for crisp rounded window chrome, and fixed 64-bit `BAR0` printing + HID telemetry in `usb`.

- **v0.13.0 (Phase 13.3: USB Mass Storage BOT/SCSI & MBR/GPT Partition Slices)**:
  - Extended `kernel/drivers/xhci.c` with Bulk-IN/Bulk-OUT endpoints (`xhci_open_bulk`, `xhci_bulk_xfer` with 16 KiB contiguous DMA bounce buffers, DCI-filtered Event Ring waiting, and `Reset Endpoint` + `CLEAR_FEATURE(ENDPOINT_HALT)` + `Set TR Dequeue` stall recovery).
  - Implemented **`kernel/drivers/usb_msc.c`** (Bulk-Only Transport `CBW`/`Data`/`CSW` + SCSI `INQUIRY`, `TEST UNIT READY` with `REQUEST SENSE` retries, `READ CAPACITY(10)`, `READ(10)`, `WRITE(10)`), registering USB drives as `/dev/usb0`..`/dev/usb3`.
  - Implemented **`kernel/drivers/part.c`** (MBR & GPT partition table scanner registering child block slices `/dev/usb0p1`, `/dev/sda1`, etc.) and hardened `kernel/fs/ext2.c` to reject ext3/ext4 journals and incompatible features so host Linux ext4 partitions are never touched on bare metal.
  - Added automatic USB ext2 mounting (`/mnt` on bare metal, `/usb` when `/mnt` is already mounted in QEMU), block-device listing in `mount`, MSC stats in `usb`, and rootless MBR+ext2 test image generation (`scripts/mkusbimg.py`) for `make run-xhci`.

- **v0.14.0 (Single-Stick Persistent UEFI+ext2 USB Boot & Read/Write FAT32 Driver)**:
  - Implemented a full read/write **FAT32 + VFAT LFN filesystem driver** (`include/eagleos/fat32.h`, `kernel/fs/fat32.c`) with BPB validation, multi-FAT updates, cluster allocation/freeing, sequential cluster caching, 8.3 NT case preservation + VFAT Long File Names, and full POSIX VFS ops (`read`, `write`, `truncate`, `lookup`, `create`, `mkdir`, `unlink`, `rmdir`, `rename`, `readdir`).
  - Implemented rootless single-stick **GPT UEFI + FAT32 ESP + persistent ext2 USB image builder** (`scripts/mkbootusb.py`, **`make usb-img`**, **`make run-usb`**) requiring zero `sudo` or `mtools`.
  - Added bare-metal-safe USB auto-mounting in `kernel/main.c` (never mounts FAT32 from internal `/dev/sda` so host OS ESP is untouched; mounts USB `ext2` at `/mnt`, external FAT32 USB sticks at `/usb`, and `EAGLE_ESP` at `/esp` or `/usb`), plus a **`/usb`** quick-jump button in `Files.app`.

- **v0.15.0 (Self-Hosting Desktop Suite: `Notes.app`, `Settings.app`, `lsblk`, & Native `tcc` GUI SDK)**:
  - Built **`Notes.app`** (`userland/wm/notes.c`, `/Applications/Notes.app`), a native GUI text & C editor with line numbers, full keyboard/mouse cursor control, `Ctrl+S`/`Ctrl+N`, live **`Build C` (`tcc`)** + **`Run`** buttons for `.c` files, and direct integration with **`Files.app`** (opening any text/code file launches it in `Notes.app`).
  - Built **`Settings.app`** (`userland/wm/settings.c`, `/Applications/Settings.app`) with live **4-theme Wallpaper switching** (*Sequoia*, *Ocean*, *Aurora*, *Obsidian*), live **Dock Intellihide vs Always Visible** switching (`WM_MSG_SET_CONFIG`), live **Precision Touchpad tuning** (`EAGLEOS_TP_GET_CFG`/`EAGLEOS_TP_SET_CFG` ioctls on `/dev/input/mouse0`: Slow/Normal/Fast speed, Tap-to-Click, Double-Tap Drag, Natural Scroll), and persistent saving to `/mnt/etc/desktop.conf`.
  - Added **`lsblk`** shell command (`SYSCTL_LSBLK`) showing block devices, partitions, sizes, filesystems, and mountpoints; baked in quote-aware Tab completion, POSIX backslash escaping, USB HID typematic key repeat, and `Makefile` `USB_BOOT_IMG`/`p2=8,p3=8` fixes.
  - Staged the native **`libeagleui` GUI SDK** (`diskfs/usr/include/eagleos/{ui.h,wm.h,syscall.h}` + `diskfs/usr/lib/libeagleui.so`) and `/mnt/hello_gui.c` starter template so GUI apps can be edited in `Notes.app` and compiled natively on EagleOS via `tcc /mnt/hello_gui.c -leagleui -o /mnt/hello_gui`.

- **v0.16.0 (USB Runtime Hot-Plugging, USB Hub Enumeration, & Safe `vfs_umount`/`eject`)**:
  - Implemented **`vfs_umount()`** / **`vfs_umount_by_device_prefix()`** (`kernel/fs/vfs.c`), **`SYS_UMOUNT`** (`78ULL`), thread-safe **`blkdev_unregister()`** with atomic `removed` guards (`-ENODEV` on dangling I/O), and a zero-UAF static partition slice pool (`part_remove_children()`).
  - Added **`umount`** and **`eject`** built-ins in `sh` plus a GUI **`Eject`** button in `Files.app` (via `ui_umount_path()` in `libeagleui.so`).
  - Extended **`kernel/drivers/xhci.c`** with Route String + Transaction Translator (TT) addressing, `xhci_configure_hub_slot()`, `xhci_disable_slot()` with full INT-IN/Bulk pipe cleanup, and `TRB_TYPE_PORT_CHG_EV` Root Hub port-change tracking.
  - Implemented **`kernel/drivers/usb_hub.c`** (USB 2.0 `0x29` & SuperSpeed `0x2A` Hub descriptor parsing, port power/reset, recursive downstream enumeration up to depth 3, and runtime downstream hot-plug polling) and **`kernel/drivers/usb_hotplug.c`** (unified `usb-svc` service thread for live plug/unplug of USB Hubs, Keyboards, Mice, and ext2/FAT32 USB drives, plus **`make run-hub`** QEMU test target).

- **v0.17.0 (Intel HDA Audio, Realtek ALC3246 Support, `/dev/audio`, & `play` WAV/Synth)**:
  - Implemented the **Intel High Definition Audio (`HDA`) driver** (`include/eagleos/hda.h`, `kernel/drivers/hda.c`) with Intel `TCSEL` DMA snoop setup (`8086:9D71`), 256-entry CORB/RIRB command transport, dynamic analog codec graph walker tailored for both QEMU `hda-duplex` and **Realtek ALC3246 (`0x10EC0256`)** (Speaker Pin `0x14` + DAC `0x02`, Headphone Pin `0x21` + DAC `0x03`, EAPD `0x70C`, automatic headphone jack presence sense `0xF09`), and a 64 KiB cyclic 16-entry BDL output stream (`48 kHz`, 16-bit S16LE, stereo) with background anti-buzz silence zeroing.
  - Added **`/dev/audio`** character device (`devfs.c`, `EAGLEOS_AUDIO_GET_INFO`, `EAGLEOS_AUDIO_SET_VOL`, `EAGLEOS_AUDIO_DRAIN`, `EAGLEOS_AUDIO_FLUSH`), **`audio`** shell diagnostic command (`SYSCTL_AUDIOINFO`), and **`noaudio`** Limine safe-boot entry.
  - Built **`/bin/play`** (`userland/audio/play.c`: `--chime`, `--beep`, `--vol`, `--mute`/`--unmute`, `--route`, and RIFF/WAVE 8/16-bit mono/stereo resampling player), seeded `/mnt/chime.wav` (`scripts/gen_chime_wav.py`), added an **Audio Output** card + **Test Chime** button to **`Settings.app`** (persisted in `/mnt/etc/desktop.conf`), integrated `.wav` click-to-play into **`Files.app`**, added **`make run-audio`**, and baked in the `run-hub` port/blockdev fixes.

- **v0.17.1 (Verified Intel HDA Audio & USB Auto-Mount Consolidation)**:
  - Fixed HDA RIRB completion latching (`RIRBCTL=0x03`, `RIRBSTS` clear before `CORBWP`) so CORB/RIRB never stalls on QEMU `intel-hda` or Intel PCH.
  - Fixed DAC output amp detection (`WCAPS` bits 3/2 instead of bit 7, fixing `AmpSteps=0 -> 74/87`) and guarded pin `SET_AMP_OUT` by `WCAPS` OutAmp bit 2 so pins without output amps (QEMU Pin `0x03`) never clobber DAC volume while Realtek ALC3246 pins (`0x14`/`0x21`) still unmute properly.
  - Widened idle `LPIB` cushion to 4096 bytes (~21 ms) with lead-in accounting so `hda_drain()` never clips the end of short tones; defaulted `make run-audio` to `QEMU_AUDIO_DRIVER ?= pipewire`.
  - Fixed Pass 2 of `usb_hotplug_mount_boot_storage()` to filter strictly on `fat32_probe_label()` so `/dev/usb0p2` (`ext2`) is never double-mounted at `/usb`.

- **v0.18.0 (Unix98 PTYs, `/proc` Virtual Filesystem, TUI `Terminal.app`, & `/proc` `SysMon.app`)**:
  - Implemented the **Unix98 Pseudoterminal (`PTY`) subsystem** (`include/eagleos/pty.h`, `kernel/drivers/pty.c`) exposing `/dev/ptmx` and `/dev/pts/0..7` via a new VFS `ops->open()` hook, full line discipline (`ICANON`, `ECHO`, `ISIG`, `ICRNL`, `OPOST|ONLCR`, `VMIN`/`VTIME`), `TIOCGPTN`/`TIOCSPTLCK`/`TIOCSCTTY`/`TIOCGWINSZ`/`TIOCSWINSZ` (`SIGWINCH`), `SYS_ISATTY`/`SYS_LSEEK` PTY routing, and updated `mlibc` `tcgetattr`/`tcsetattr` sysdeps.
  - Implemented the **`/proc` virtual filesystem** (`include/eagleos/procfs.h`, `kernel/fs/procfs.c`) mounted at `/proc` with live `/proc/version`, `/proc/uptime`, `/proc/meminfo`, `/proc/cpuinfo`, `/proc/mounts`, `/proc/filesystems`, `/proc/devices`, `/proc/stat`, `/proc/self`, and `/proc/<pid>/{status,cmdline,stat}`.
  - Upgraded **`Terminal.app`** (`userland/wm/terminal.c`) from pipes to `/dev/ptmx` + `/dev/pts/N` with live `TIOCSWINSZ`, VT100/ANSI cursor addressing (`H`/`f`/`A`/`B`/`C`/`D`/`G`), erase (`J`/`K`), reverse video (`7m`/`27m`) + background colors, cursor visibility (`?25l`/`?25h`), DSR (`6n`), and raw-mode key handling for `kilo`, `dash`, `lua`, and `sh` job control.
  - Upgraded **`SysMon.app`** (`userland/wm/sysmon.c`) to read live `/proc/meminfo`, `/proc/cpuinfo`, `/proc/stat`, and `/proc/uptime`; expanded `/bin/abitest` to **20 suites** (Suite #19 PTY + Suite #20 `/proc`); added `.gitignore` and refreshed `README.md`.

- **v0.19.0-19.1 (Phase 19.1: SMP Multi-Core AP Bring-Up, Per-CPU Architecture, AP LAPIC Timers, & IPI TLB Shootdowns)**:
  - Implemented per-CPU `struct cpu_local` (`IA32_GS_BASE`/`SWAPGS` compatible at `%gs:0`, `%gs:8`, `%gs:16`), per-CPU GDT/TSS/16 KiB IST1 double-fault stacks (`gdt_init_cpu()`), and per-CPU `syscall_init_cpu()` + `vmm_init_ap_pat()`.
  - Implemented Limine MP Application Processor bring-up (`include/eagleos/smp.h`, `kernel/arch/x86_64/smp.c`, `limine_mp_request`), `lapic_init_ap()` with 100 Hz periodic AP LAPIC timers, and xAPIC/x2APIC IPI delivery (`IRQ_IPI_TLB_VECTOR=240`, `IRQ_IPI_RESCHED_VECTOR=241`, `IRQ_IPI_HALT_VECTOR=242`).
  - Wired lock-free synchronous IPI TLB shootdowns (`smp_tlb_shootdown()`) into `vmm_clone_address_space_cow`, `vmm_handle_cow_fault`, `vmm_unmap_page_in`, and `vmm_protect_range`, plus AP freeze (`smp_halt_other_cpus()`) on `kpanic()`.
  - Upgraded `/proc/cpuinfo`, `/proc/stat`, `cpu`, `apic`, `SysMon.app`, `abitest` (Suite #21 TLB shootdown stress), `limine.conf` (`Safe -v nosmp`), and added **`make run-smp`** (`-smp 4`).

- **v0.19.0 (Phase 19.2: Kernel Lock Audit, Per-CPU Scheduler Runqueues, Parallel AP Execution, & Live Core Meters)**:
  - Completed full kernel lock audit: converted `kernel/fs/ext2.c` from IRQ-disabling spinlock to a yield-friendly atomic mutex (matching `fat32.c`/`xhci.c`), re-enabled IRQs (`sti`) around Ring 3 CoW page faults in `kernel/core/exception.c`, serialized `serial.c` TX with `serial_tx_lock` + `serial_force_unlock()`, added per-address-space `mm_busy` locking for `brk`/`mmap`/`mprotect`/`munmap`/`fork`, and baked in IRQ-safe `smp_tlb_shootdown()` (`cli` while holding `tlb_lock`).
  - Replaced the single-core scheduler with **per-CPU FIFO runqueues + work-stealing** (`SCHED_MAX_THREADS=96`, per-CPU `current_slot`/`idle_slot`/`prev_slot` in `struct cpu_local`, atomic `sched_finish_switch_locked()`, `IRQ_IPI_RESCHED_VECTOR=241` idle-CPU wakeups, SMP-safe sibling exit teardown, and parallel `sched_on_tick()` across all online APs).
  - Added Linux-standard `cpuN <busy> 0 0 <idle>` + `ctxt` telemetry to `/proc/stat`, per-core `busy`/`idle`/`sw`/`tlb`/`ipi` columns in `cpu`, `CPU` column in `ps`, live 1 Hz per-core utilization bars (`C0`–`C3`) in **`SysMon.app`**, **Suite #22** (4-worker parallel SMP stress) in `/bin/abitest`, and hardened `scripts/setup-toolchain.sh` with `~/.local/eagleos-toolchain` auto-detection.

- **v0.20.0-20.1 (Phase 20.1: Lock-Free Triple-Buffered `/dev/shm` Compositor, Desktop Hover/Scroll Throttling, & Round-Robin SMP IPI Balancing)**:
  - Implemented a wait-free, linearizable **triple-buffered `/dev/shm` mailbox** (`struct eagle_wm_shm_hdr`, `WM_FLAG_SHM_RING`) across `include/eagleos/wm.h`, `include/eagleos/ui.h`, `userland/libeagleui/eagleui.c`, and `userland/wm/eagledm.c` (plus `SHMFS_MAX_PAGES = 8192` / 32 MiB in `kernel/fs/shmfs.c`), eliminating all mid-draw tearing and flickering under parallel SMP execution.
  - Decoupled `/proc` telemetry sampling from UI rendering in **`SysMon.app`** (`userland/wm/sysmon.c`: steady 1 Hz `CLOCK_MONOTONIC` cadence + button-only hover zone diffing), eliminating 100% CPU hover spikes; added clamped scroll-wheel & hover-zone filtering to **`Notes.app`** and **`FontView.app`**.
  - Added a round-robin idle-CPU wakeup cursor (`rr_idle_cursor`) to `enqueue_thread_locked()` in `kernel/sched/sched.c` so periodic kernel daemon wakeups and reschedule IPIs balance evenly across all online APs.

- **v0.20.0 (Kernel CSPRNG `/dev/urandom`, SNTP `/bin/ntpdate`, & Real-World HTTPS/TLS 1.2/1.3 via mbedTLS 3.6.6)**:
  - Implemented a pure-integer SMP-safe **ChaCha20 kernel CSPRNG** (`include/eagleos/random.h`, `kernel/core/random.c`) seeded from hardware `RDSEED`/`RDRAND`, `RDTSC`, CMOS RTC, and LAPIC ticks, exposing `/dev/urandom`, `/dev/random`, **`SYS_GETRANDOM` (`79`)**, and `mlibc`'s `sys_getentropy()`.
  - Added spinlock-protected `rtc_set_realtime()` and **`SYS_CLOCK_SETTIME` (`80`)**, powering **`/bin/ntpdate`** (`userland/net/ntpdate.c`: RFC 4330 SNTPv4 UDP client with `-q` query mode and UTC clock sync) so X.509 certificate validity dates stay accurate.
  - Added **`ports/mbedtls.sh`** (`mbedTLS 3.6.6 LTS` static cross-port + Mozilla CA trust bundle staged to `/etc/ssl/certs/ca-certificates.crt`) and **`userland/net/tls_client.h`**, upgrading both **`/bin/fetch`** (`https://`, SNI, CA verification, HTTP→HTTPS redirects, `-k`, `--cacert`, `-v`) and **`/bin/pkg`** (HTTPS package repositories + redirects) with automatic detection in `toolchain/build-toolchain.sh`.
  - Expanded `/bin/abitest` to **23 suites** (Suite #23: `/dev/urandom`, `SYS_GETRANDOM`, and `SYS_CLOCK_SETTIME` round-trip).

- **v0.21.0 (Kernel VMA Subsystem, Demand-Paged Anonymous & File-Backed `mmap`, & `/proc/<pid>/maps`)**:
  - Implemented a per-address-space **VMA table** (`VMM_MAX_VMAS = 64`, `struct vmm_vma` in `include/eagleos/vmm.h` & `kernel/mm/vmm.c`) supporting interval punching/splitting (`vmm_vma_remove_range_locked`, `vmm_vma_protect_range_locked`), refcounted `file_node` cloning across `fork()`, and clean teardown in `vmm_destroy_address_space()`.
  - Implemented lock-safe **demand paging** (`vmm_handle_page_fault()`): `MAP_PRIVATE` anonymous and file-backed `mmap()` regions allocate zero PMM pages up front and fault pages in lazily on `#PF` (or transparently inside `vmm_check_user_range()` for `read`/`write`/`futex`) with POSIX tail zero-fill, `PROT_NONE` guard support, and `file_node` persistence after `close(fd)`.
  - Added **`/proc/<pid>/maps`** (`/proc/self/maps`) in `kernel/fs/procfs.c`, `demand_faults` counters in `/proc/stat` and `mem`, **Suite #24** in `/bin/abitest`, and baked the `library static` target fix into `ports/mbedtls.sh`.

- **v0.21.1 (Complete `[elf]`/`[stack]` VMAs, Toybox `/bin/` Hard Links + `/rescue/`, C++20 `libstdc++`, `dlopen`/`dlsym`, & QuickJS `2026-06-04`)**:
  - Raised `VMM_MAX_VMAS` to `128`, added `VMA_FLAG_ELF` & `VMA_FLAG_STACK` registration in `kernel/core/elf.c`, and labeled `[elf]` & `[stack]` in `/proc/<pid>/maps` so even static freestanding binaries report complete memory maps.
  - Added USTAR type `'1'` hard-link unpacking in `kernel/fs/tarfs.c`; switched `/bin/` POSIX utilities (`cat`, `ls`, `grep`, `wc`, `sed`, `sort`, `head`, `tail`, `date`, `sleep`, `uname`, etc.) to zero-overhead Toybox hard links while preserving static freestanding fallbacks in `/rescue/`.
  - Added **`dlopen`/`dlsym`/`dladdr`/`dlclose` verification** (`userland/examples/dlplug.c` -> `/mnt/lib/libdlplug.so`, `userland/examples/dltest.c` -> `/mnt/bin/dltest`).
  - Added **C++17/20 `libstdc++` support** (`toolchain/scripts/patch_gcc.py` `*-eagleos*` `libstdc++-v3` cross-config + POSIX threads, standalone Step 6 `--from=6` in `toolchain/build-toolchain.sh`, and `userland/examples/cxxtest.cpp` -> `/mnt/bin/cxxtest`).
  - Added **`ports/quickjs.sh`** cross-compiling Fabrice Bellard's **QuickJS `2026-06-04`** ES2025 JavaScript runtime into `/mnt/bin/qjs`, and expanded `/bin/abitest` to **25 suites**.

- **v0.22.0 (Current — PCIe NVMe 1.x/2.0 Storage Driver, ACPI Power Telemetry `/proc/power`, & `eagledm` Power Indicator)**:
  - Implemented a native **PCIe NVMe 1.x/2.0 driver** (`include/eagleos/nvme.h`, `kernel/drivers/nvme.c`) supporting Admin & I/O SQ/CQ pairs, `Identify Controller`/`Namespace`, 512 B & 4096 B native LBAs, `blkdev` + GPT/MBR partition scanning (`/dev/nvme0n1p*`), bare-metal host-SSD protection (never auto-mounts non-EagleOS NVMe partitions), and safe `EAGLE_NVME` test volume mounting at `/nvme`.
  - Added **ACPI power & battery telemetry** (`include/eagleos/acpi.h`, `kernel/drivers/acpi.c`): extracts FADT `Preferred_PM_Profile`, `ECDT`, and read-only DSDT/SSDT `PNP0C0A`/`ACPI0003`/`PNP0C09`/`PNP0C0D` hardware presence, exposing **`/proc/power`**, **`power`** / **`nvme`** shell commands, and a live power/battery pill indicator in `eagledm`'s top panel.
  - Added **USTAR `st_mtime` timestamps** (`tarfs.c`, `vfs.h`, `syscall.h`, `mlibc` `generic.cpp`), expanded `/bin/abitest` to **26 suites**, and baked all `v0.21.1` toolchain/port fixes (`gnu-user.opt`, `patch_gcc.py` POSIX threads, `mlibc` `_POSIX_TIMEOUTS`, `build-toolchain.sh` `gthr-default.h`, `ports/quickjs.sh`, and `Makefile` Toybox `-s` check) cleanly into the tree.

## Upcoming Milestones
- **v0.11.0+ (Graphical Desktop, Hybrid `.app` Bundles, & JVM Target)** — User-space EagleOS Compositor, FreeType + HarfBuzz (Fira Code ligatures), native GUI toolkit with Global Menu IPC, Top Panel, Dock, drag-and-drop `/Applications` + Trash hygiene, and long-term Java/OpenJDK (Zero -> HotSpot) port.
