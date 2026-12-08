# EagleOS Architecture (v0.3.0)

## Boot & Core Infrastructure

1. UEFI or BIOS loads Limine, which loads `boot/kernel.elf` via Limine base revision 6.
2. Early boot brings up COM1 serial, 64-bit GDT/TSS (with dedicated IST1 double-fault stack), IDT exception gates (0-31), hardware IRQ gates (32-47), and the APIC spurious vector (255).
3. The legacy 8259 PIC is remapped to vectors 32-47 and permanently masked.
4. Framebuffer console, PMM, 4-level VMM, and the dynamic kernel heap initialize in strict layering order: `PMM -> VMM -> Heap`.
5. ACPI RSDP -> XSDT/RSDT -> MADT is parsed through read-only VMM mappings; Local APIC and IOAPIC registers are mapped uncacheable (`PCD | PWT | NX`).
6. The 100 Hz periodic LAPIC timer is calibrated against PIT Channel 2; PS/2 keyboard (IRQ1 -> vector 33) and COM1 serial (IRQ4 -> vector 36) are routed through the IOAPIC.

## Virtual Memory & Address Spaces

- `vmm_init()` reserves two unused higher-half PML4 slots (512 GiB each) and pre-allocates their top-level PDPT pages:
  - **MMIO/ACPI window** for `vmm_map_mmio()` and `vmm_map_ro()`.
  - **Kernel Heap window** for `kmalloc()` expansion.
- `vmm_create_address_space()` allocates a fresh PML4 with zeroed lower-half entries (`0..255`) and shared upper-half kernel entries (`256..511`), so later kernel heap or MMIO mappings are automatically visible in every address space.
- `vmm_unmap_page_in()` clears leaf PTEs, issues `invlpg`, and prunes empty page tables while preserving shared kernel PDPTs.
- `vmm_destroy_address_space()` tears down all lower-half user page tables (and optionally mapped user pages) cleanly.

## Kernel Heap & Locking

- `kernel/mm/heap.c` implements a 16-byte aligned, doubly-linked block allocator with magic sentinels (`HEAP_MAGIC_USED` / `HEAP_MAGIC_FREE`), immediate forward/backward coalescing, in-place `krealloc` shrink/grow, and automatic VMM/PMM page expansion up to 64 MiB.
- Shared subsystems (`PMM`, `VMM`, `Heap`, `Keyboard`, `Serial`) use atomic TTAS `spinlock_t` with IRQ-save/restore (`spinlock_irq_save`/`spinlock_irq_restore`), enforcing a strict lock order: `heap -> vmm -> pmm`.
