# EagleOS architecture (v0.1.0)

## Boot path

1. UEFI or BIOS loads the bundled Limine bootloader.
2. Limine reads `limine.conf` and loads `boot/kernel.elf` using the Limine
   protocol.
3. The kernel validates the Limine base revision and obtains the framebuffer,
   physical memory map, and higher-half direct map (HHDM).
4. EagleOS installs its own GDT/TSS, exception IDT entries, and PIC IRQ gates.
5. The framebuffer console is initialized; the physical page allocator is
   built from Limine `USABLE` memory-map entries; PS/2 keyboard input is
   initialized when available.
6. The PIT is programmed for 100 Hz and IRQ0 is enabled. The shell then accepts
   PS/2 keyboard or COM1 serial input.

## Interrupt model

CPU exceptions use vectors 0-31. The 8259 PIC is remapped to vectors 32-47.
Only IRQ0 (PIT) is unmasked. Keyboard input is polled from the i8042 controller
rather than delivered through IRQ1. Any unexpected enabled PIC line is masked
and acknowledged to avoid a repeated interrupt storm.

The IRQ entry stub saves general-purpose registers, aligns the stack for the
System V AMD64 C ABI, calls `irq_dispatch`, restores the interrupted state, and
returns with `iretq`. Kernel C code is compiled without the x86-64 red zone and
without SSE/x87 use.

## Physical memory manager

The PMM uses Limine's HHDM to address physical pages. At initialization, each
whole 4 KiB page in a `LIMINE_MEMMAP_USABLE` range is linked into a free list.
`pmm_alloc_page()` removes one page and zeroes it. `pmm_free_page()` returns a
page to the free list after checking alignment and that it belongs to a usable
range. The allocator is single-CPU and is not safe for concurrent access; it is
not a virtual-memory manager and does not provide `kmalloc` yet.

## Shell

The shell is a kernel-mode command interpreter. It has a fixed 127-character
input line buffer and no process isolation. Output is mirrored to the
framebuffer console and COM1. The shell is deliberately small and only exposes
commands implemented by the kernel.

## Important boundaries

- There is no scheduler; one kernel execution context runs the shell.
- There is no ring-3 user mode, system-call interface, dynamic linker, or libc.
- There is no block-device, partition, or filesystem layer.
- USB keyboards are not supported; use a PS/2-compatible keyboard or COM1.
- No APIC/SMP support is implemented. The interrupt setup targets the legacy
  8259 PIC and PIT.
- There is no ACPI poweroff or full platform reboot abstraction.
