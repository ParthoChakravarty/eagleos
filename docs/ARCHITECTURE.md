# EagleOS Architecture (v0.5.0)

## Privilege Boundary & System Calls

- **GDT & TSS (`kernel/arch/x86_64/gdt.c`):** Selectors are ordered `0x08` (Kernel Code), `0x10` (Kernel Data), `0x18` (User Data), `0x20` (User Code) so 64-bit `SYSRET` loads `SS=0x1B` and `CS=0x23` with `STAR[63:48]=0x0010`. `tss.rsp0` is updated on every context switch.
- **SWAPGS Invariant (`syscall_entry.S`, `irqs.S`, `exceptions.S`):**
  - In Ring 0: `IA32_GS_BASE` points to `bsp_cpu_local` (`kernel_rsp`, `user_rsp`), `IA32_KERNEL_GS_BASE` holds user GS.
  - In Ring 3: `IA32_KERNEL_GS_BASE` points to `bsp_cpu_local`.
  - `syscall_entry`, `irq_common` (when `CS & 3 != 0`), `isr_common` (when `CS & 3 != 0`), and `enter_usermode` swap GS strictly at Ring 3 <-> Ring 0 boundaries.
- **User Memory Protection:** `syscall.c` validates every user buffer and string against `vmm_check_user_range()` before copying, rejecting invalid or kernel-space pointers with `-EFAULT`. Ring 3 CPU exceptions (`#PF`, `#GP`, `#DE`, `#UD`) terminate only the offending process, reclaim its entire user address space and FD table, and return cleanly to the parent via `waitpid`.

## Process Execution & ELF64 Loader

- `kernel/core/elf.c` loads static x86-64 ELF64 executables from VFS into a fresh `vmm_address_space`, maps `PT_LOAD` segments with per-segment `WRITABLE`/`NO_EXECUTE`/`USER` permissions, maps a `32 KiB` Ring 3 stack at `0x00007FFFFFF00000`, and builds a 16-byte-aligned System V AMD64 initial stack containing `argc`, `argv`, `envp`, and `auxv` (`AT_PHENT`, `AT_PHNUM`, `AT_PAGESZ`, `AT_ENTRY`, `AT_EXECFN`).
- `kmain()` spawns `/bin/init` in Ring 3, which displays `/etc/motd` and supervises `/bin/sh`.

## Console & Memory Improvements

- **PMM (`kernel/mm/pmm.c`):** Uses a physical page bitmap carved from usable RAM alongside the intrusive free list for strictly O(1) allocation, deallocation, and double-free rejection even on multi-gigabyte bare-metal machines.
- **Console (`kernel/core/console.c`):** Implements a `VFS_TYPE_CHARDEV` vnode attached to every process's `fd 0/1/2`, a visible teal underline cursor, overwrite-safe cell clearing, ANSI CSI cursor/erase escapes, and race-free sequence-counted blocking reads woken immediately by `IRQ1` (PS/2) and `IRQ4` (COM1).
