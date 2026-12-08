CC         ?= gcc
HOSTCC     ?= cc
QEMU       ?= qemu-system-x86_64
BUILD_TYPE ?= debug

BUILD    := build
KERNEL   := $(BUILD)/kernel.elf
ESP      := $(BUILD)/esp
ISO_ROOT := $(BUILD)/iso-root
ISO      := $(BUILD)/eagleos-$(shell sed -n 's/^#define EAGLEOS_VERSION "\([^"]*\)"/\1/p' kernel/main.c).iso

OVMF_CODE ?= $(shell for p in /usr/share/edk2/ovmf/OVMF_CODE.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/qemu/OVMF_CODE.fd; do test -f "$$p" && { echo "$$p"; break; }; done)

SOURCES := \
    kernel/main.c \
    kernel/drivers/acpi.c \
    kernel/drivers/framebuffer.c \
    kernel/drivers/ioapic.c \
    kernel/drivers/keyboard.c \
    kernel/drivers/lapic.c \
    kernel/drivers/pic.c \
    kernel/drivers/serial.c \
    kernel/core/console.c \
    kernel/core/exception.c \
    kernel/core/irq.c \
    kernel/core/panic.c \
    kernel/core/shell.c \
    kernel/core/spinlock.c \
    kernel/core/string.c \
    kernel/mm/heap.c \
    kernel/mm/pmm.c \
    kernel/mm/vmm.c \
    kernel/time/timer.c \
    kernel/arch/x86_64/gdt.c \
    kernel/arch/x86_64/idt.c

ASM_SOURCES := \
    kernel/arch/x86_64/exceptions.S \
    kernel/arch/x86_64/gdt_load.S \
    kernel/arch/x86_64/irqs.S

OBJECTS := \
    $(SOURCES:%.c=$(BUILD)/%.o) \
    $(ASM_SOURCES:%.S=$(BUILD)/%.o)

CPPFLAGS := -Iinclude -Ithird_party/limine-protocol/include

ifeq ($(BUILD_TYPE),release)
OPT_FLAGS := -O2 -DNDEBUG
else
OPT_FLAGS := -O1 -g -DEAGLEOS_DEBUG
endif

CFLAGS := \
    -std=gnu11 $(OPT_FLAGS) -Wall -Wextra -Wshadow -Wconversion \
    -ffreestanding -fno-builtin -fno-stack-protector -fno-stack-check \
    -fno-PIC -fno-PIE -fno-common \
    -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -ffunction-sections -fdata-sections -fcf-protection=none \
    -m64 -march=x86-64 -mno-mmx -mno-sse -mno-80387 \
    -mno-red-zone -mcmodel=kernel

ASFLAGS := -g -m64 -fno-pic -fno-pie

LDFLAGS := \
    -nostdlib -static -no-pie \
    -Wl,-z,max-page-size=0x1000 \
    -Wl,-z,noexecstack \
    -Wl,--gc-sections \
    -Wl,-m,elf_x86_64 \
    -Wl,-T,linker.ld

.PHONY: all kernel image iso run run-iso run-bios check clean help

all: image

help:
	@echo "Targets: all image kernel iso run run-iso run-bios check clean"
	@echo "Options: BUILD_TYPE=debug (default) | BUILD_TYPE=release"
	@echo "  image    Build kernel and UEFI ESP directory (no QEMU required)"
	@echo "  iso      Build hybrid BIOS/UEFI bootable ISO (requires xorriso)"
	@echo "  run      Boot UEFI image in QEMU using an OVMF firmware file"
	@echo "  run-iso  Boot hybrid ISO in QEMU with UEFI firmware"
	@echo "  run-bios Boot hybrid ISO in QEMU with SeaBIOS"

kernel: $(KERNEL)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: %.c | $(BUILD)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.S | $(BUILD)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -c $< -o $@

$(KERNEL): $(OBJECTS) linker.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(OBJECTS) -o $@

image: $(KERNEL)
	rm -rf $(ESP)
	mkdir -p $(ESP)/EFI/BOOT $(ESP)/boot
	cp third_party/limine/BOOTX64.EFI $(ESP)/EFI/BOOT/BOOTX64.EFI
	cp boot/limine/limine.conf $(ESP)/limine.conf
	cp boot/limine/limine.conf $(ESP)/EFI/BOOT/limine.conf
	cp $(KERNEL) $(ESP)/boot/kernel.elf
	@echo "UEFI ESP directory ready ($(BUILD_TYPE)): $(ESP)"

$(BUILD)/limine: third_party/limine/limine.c third_party/limine/limine-bios-hdd.h
	$(HOSTCC) -O2 -std=gnu11 -Wall -Wextra $< -o $@

iso: $(KERNEL) $(BUILD)/limine
	rm -rf $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/EFI/BOOT $(ISO_ROOT)/boot
	cp third_party/limine/BOOTX64.EFI $(ISO_ROOT)/EFI/BOOT/BOOTX64.EFI
	cp third_party/limine/limine-bios.sys $(ISO_ROOT)/limine-bios.sys
	cp third_party/limine/limine-bios-cd.bin $(ISO_ROOT)/boot/limine-bios-cd.bin
	cp third_party/limine/limine-uefi-cd.bin $(ISO_ROOT)/boot/limine-uefi-cd.bin
	cp boot/limine/limine.conf $(ISO_ROOT)/limine.conf
	cp $(KERNEL) $(ISO_ROOT)/boot/kernel.elf
	@command -v xorriso >/dev/null || { echo "xorriso is required to build the ISO."; exit 1; }
	xorriso -as mkisofs -R -r -J \
	    -b boot/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
	    -apm-block-size 2048 --efi-boot boot/limine-uefi-cd.bin -efi-boot-part -efi-boot-image \
	    --protective-msdos-label $(ISO_ROOT) -o $(ISO)
	$(BUILD)/limine bios-install $(ISO)
	@echo "Bootable hybrid ISO created: $(ISO)"

run: image
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    -drive format=raw,file=fat:rw:$(abspath $(ESP)) \
	    -serial stdio -monitor none

run-iso: iso
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    -cdrom $(ISO) -boot d -serial stdio -monitor none

run-bios: iso
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -cdrom $(ISO) \
	    -boot d -serial stdio -monitor none

check: $(KERNEL)
	@echo "Checking kernel ELF..."
	readelf -h $(KERNEL) | grep -E 'Class:|Machine:|Entry point'
	@! nm -u $(KERNEL) | grep . || { echo "Unresolved symbols found."; exit 1; }
	@! objdump -d $(KERNEL) | grep -E 'xmm|ymm|mm0|fld|fst' || { echo "Unexpected SSE/x87 instructions found."; exit 1; }
	@echo "No unresolved symbols and no SSE/x87 instructions."

clean:
	rm -rf $(BUILD)
