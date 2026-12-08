# EagleOS architecture (v0.2.0)

## Boot path

1. UEFI or BIOS loads the bundled Limine bootloader.
2. Limine reads `limine.conf` and loads `boot/kernel.elf` using Limine base revision 6.
3. The kernel initializes COM1 serial output, GDT/TSS, CPU exception gates (0-31), hardware IRQ gates (32-47), and the APIC spurious vector (255).
4. The legacy 8259 PIC is remapped to vectors 32-47 and fully masked.
5. The framebuffer console, physical page allocator (PMM), and 4-level virtual memory manager (VMM) are initialized.
6. The VMM reserves an unused higher-half PML4 slot for mapping ACPI tables (read-only) and device MMIO registers (uncacheable, write-through).
7. EagleOS parses ACPI RSDP -> XSDT/RSDT -> MADT to discover the Local APIC, IOAPICs, and ISA Interrupt Source Overrides.
8. Local APIC and IOAPIC are brought online; the LAPIC periodic timer is calibrated against PIT Channel 2 (10 ms one-shot) and armed at 100 Hz on vector 32.
9. PS/2 keyboard (ISA IRQ1 -> vector 33) and COM1 serial (ISA IRQ4 -> vector 36) are routed through the IOAPIC to the BSP Local APIC, interrupts are enabled (`sti`), and the interactive shell starts.

## Interrupt model

- Vectors 0-31: CPU exceptions (Double Fault uses dedicated IST1 stack).
- Vector 32: 100 Hz timer tick (LAPIC periodic timer; PIT IRQ0 fallback if APIC is absent).
- Vector 33: PS/2 keyboard IRQ1 (ring-buffered, AUX mouse bytes filtered).
- Vector 36: COM1 serial receive IRQ4 (ring-buffered).
- Vector 255: Local APIC spurious interrupt handler (`iretq` with no EOI).
- The shell uses an atomic `cli` -> poll -> `sti; hlt` idle loop so the CPU sleeps between interrupts without lost-wakeup races.

## Memory management

- **PMM:** Freelist of usable 4 KiB pages discovered from Limine's memory map and addressed via HHDM.
- **VMM:** Walks the active 4-level CR3 page tables via HHDM, allocating intermediate page tables from the PMM as needed, and maps ACPI tables and uncacheable MMIO regions in a dedicated higher-half PML4 slot.
