CC         ?= gcc
AR         ?= ar
HOSTCC     ?= cc
QEMU       ?= qemu-system-x86_64
TAR        ?= tar
PYTHON3    ?= python3
MKFS_EXT2  ?= $(shell command -v mkfs.ext2 || echo /usr/sbin/mkfs.ext2)
FONT_TTF   ?=
BUILD_TYPE ?= debug

BUILD          := build
KERNEL         := $(BUILD)/kernel.elf
USER_BUILD     := $(BUILD)/userland
USER_LIB       := $(USER_BUILD)/libeagle.a
INITRAMFS_ROOT := $(BUILD)/initramfs-root
INITRAMFS      := $(BUILD)/initramfs.tar
DISK_IMG       := $(BUILD)/disk.img
ESP            := $(BUILD)/esp
ISO_ROOT       := $(BUILD)/iso-root
ISO            := $(BUILD)/eagleos-$(shell sed -n 's/^#define EAGLEOS_VERSION "\([^"]*\)"/\1/p' kernel/main.c).iso
USB_BOOT_IMG   := $(BUILD)/eagleos-$(shell sed -n 's/^#define EAGLEOS_VERSION "\([^"]*\)"/\1/p' kernel/main.c)-usb.img
USB_FAT32_IMG  := $(BUILD)/usb_fat32.img
NVME_TEST_IMG  := $(BUILD)/nvme_test.img

OVMF_CODE ?= $(shell for p in /usr/share/edk2/ovmf/OVMF_CODE.fd /usr/share/OVMF/OVMF_CODE.fd /usr/share/qemu/OVMF_CODE.fd; do test -f "$$p" && { echo "$$p"; break; }; done)

SOURCES := \
    kernel/main.c \
    kernel/drivers/acpi.c \
    kernel/drivers/uacpi_shim.c \
    kernel/drivers/uacpi_power.c \
    kernel/drivers/ahci.c \
    kernel/drivers/blkdev.c \
    kernel/drivers/e1000e.c \
    kernel/drivers/framebuffer.c \
    kernel/drivers/hda.c \
    kernel/drivers/hid_parser.c \
    kernel/drivers/i2c_dw.c \
    kernel/drivers/i2c_hid.c \
    kernel/drivers/ioapic.c \
    kernel/drivers/keyboard.c \
    kernel/drivers/lapic.c \
    kernel/drivers/mouse.c \
    kernel/drivers/nvme.c \
    kernel/drivers/part.c \
    kernel/drivers/pci.c \
    kernel/drivers/pic.c \
    kernel/drivers/pty.c \
    kernel/drivers/rtc.c \
    kernel/drivers/serial.c \
    kernel/drivers/touchpad.c \
    kernel/drivers/virtio_blk.c \
    kernel/drivers/virtio_net.c \
    kernel/drivers/usb_hid.c \
    kernel/drivers/usb_hotplug.c \
    kernel/drivers/usb_hub.c \
    kernel/drivers/usb_msc.c \
    kernel/drivers/xhci.c \
    kernel/core/console.c \
    kernel/core/elf.c \
    kernel/core/exception.c \
    kernel/core/irq.c \
    kernel/core/panic.c \
    kernel/core/random.c \
    kernel/core/shell.c \
    kernel/core/spinlock.c \
    kernel/core/string.c \
    kernel/fs/devfs.c \
    kernel/fs/ext2.c \
    kernel/fs/fat32.c \
    kernel/fs/procfs.c \
    kernel/fs/ramfs.c \
    kernel/fs/shmfs.c \
    kernel/fs/tarfs.c \
    kernel/fs/vfs.c \
    kernel/ipc/pipe.c \
    kernel/ipc/unix_sock.c \
    kernel/net/arp.c \
    kernel/net/eth.c \
    kernel/net/icmp.c \
    kernel/net/ipv4.c \
    kernel/net/netdev.c \
    kernel/net/socket.c \
    kernel/net/tcp.c \
    kernel/net/udp.c \
    kernel/mm/heap.c \
    kernel/mm/pmm.c \
    kernel/mm/vmm.c \
    kernel/sched/sched.c \
    kernel/syscall/syscall.c \
    kernel/time/timer.c \
    kernel/arch/x86_64/gdt.c \
    kernel/arch/x86_64/idt.c \
    kernel/arch/x86_64/smp.c

ASM_SOURCES := \
    kernel/arch/x86_64/context_switch.S \
    kernel/arch/x86_64/exceptions.S \
    kernel/arch/x86_64/gdt_load.S \
    kernel/arch/x86_64/irqs.S \
    kernel/arch/x86_64/syscall_entry.S

UACPI_SOURCES := $(wildcard third_party/uacpi/source/*.c)
UACPI_OBJECTS := $(UACPI_SOURCES:%.c=$(BUILD)/%.o)

OBJECTS := \
    $(UACPI_OBJECTS) \
    $(SOURCES:%.c=$(BUILD)/%.o) \
    $(ASM_SOURCES:%.S=$(BUILD)/%.o)

LIBC_C_SOURCES := \
    libc/syscall.c \
    libc/string.c \
    libc/stdio.c \
    libc/malloc.c

LIBC_S_SOURCES := \
    libc/crt0.S

LIBC_OBJECTS := \
    $(LIBC_C_SOURCES:%.c=$(USER_BUILD)/%.o) \
    $(LIBC_S_SOURCES:%.S=$(USER_BUILD)/%.o)

# Core freestanding EagleOS binaries always staged directly in /bin/
CORE_BIN_PROGS := \
    $(USER_BUILD)/bin/init \
    $(USER_BUILD)/bin/sh \
    $(USER_BUILD)/bin/hello \
    $(USER_BUILD)/bin/ln \
    $(USER_BUILD)/bin/forktest \
    $(USER_BUILD)/bin/ifconfig \
    $(USER_BUILD)/bin/ping \
    $(USER_BUILD)/bin/abitest \
    $(USER_BUILD)/bin/faulttest \
    $(USER_BUILD)/bin/fbdemo

# Freestanding POSIX fallback binaries staged in /rescue/ (and /bin/ if toybox is absent)
RESCUE_PROGS := \
    $(USER_BUILD)/bin/ls \
    $(USER_BUILD)/bin/cat \
    $(USER_BUILD)/bin/uname \
    $(USER_BUILD)/bin/grep \
    $(USER_BUILD)/bin/wc \
    $(USER_BUILD)/bin/date \
    $(USER_BUILD)/bin/sleep

USER_BINS := $(CORE_BIN_PROGS) $(RESCUE_PROGS)

TOYBOX_APPLETS := basename cat cmp cut date dirname echo env false grep head \
    ls mkdir mv od printf pwd rm rmdir sed seq sleep sort strings tail tee \
    test tr true uname uniq wc xargs yes

INITRAMFS_FILES := $(shell find initramfs -type f 2>/dev/null)

CPPFLAGS := -DEAGLEOS_KERNEL -Iinclude -Ithird_party/limine-protocol/include -Ithird_party/uacpi/include
UACPI_CFLAGS := -std=gnu11 $(OPT_FLAGS) -Wall -Wextra -Wno-unused-parameter \
    -ffreestanding -fno-builtin -fno-stack-protector -fno-stack-check \
    -fno-PIC -fno-PIE -fno-common \
    -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -ffunction-sections -fdata-sections -fcf-protection=none \
    -m64 -march=x86-64 -mno-mmx -mno-sse -mno-80387 \
    -mno-red-zone -mcmodel=kernel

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

USER_CPPFLAGS := -Iinclude -Ilibc/include

USER_CFLAGS := \
    -std=gnu11 $(OPT_FLAGS) -Wall -Wextra -Wshadow -Wconversion \
    -ffreestanding -fno-builtin -fno-stack-protector -fno-stack-check \
    -fno-PIC -fno-PIE -fno-common \
    -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -ffunction-sections -fdata-sections -fcf-protection=none \
    -m64 -march=x86-64 -mno-red-zone

USER_LDFLAGS := \
    -nostdlib -static -no-pie \
    -Wl,-z,max-page-size=0x1000 \
    -Wl,-z,noexecstack \
    -Wl,--gc-sections \
    -Wl,-m,elf_x86_64 \
    -Wl,-T,userland/user.ld

QEMU_AUDIO_DRIVER ?= pipewire
QEMU_SMP ?= 4
QEMU_VIDEO_ARGS := -vga none -device VGA,edid=on,xres=800,yres=600 -display gtk,zoom-to-fit=on
QEMU_DISK_ARGS  := -drive if=none,id=disk0,file=$(abspath $(DISK_IMG)),format=raw -device virtio-blk-pci,drive=disk0,disable-legacy=off
QEMU_AHCI_ARGS  := -drive if=none,id=disk0,file=$(abspath $(DISK_IMG)),format=raw -device ide-hd,drive=disk0,bus=ide.1
QEMU_NET_ARGS   := -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-legacy=off
QEMU_E1000E_ARGS := -netdev user,id=net0 -device e1000e,netdev=net0
QEMU_XHCI_ARGS   := -device qemu-xhci,id=xhci,p2=8,p3=8 -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 -drive if=none,id=usbdisk0,file=$(abspath $(BUILD)/usb_test.img),format=raw -device usb-storage,bus=xhci.0,drive=usbdisk0 -drive if=none,id=usbfat0,file=$(abspath $(USB_FAT32_IMG)),format=raw -device usb-storage,bus=xhci.0,drive=usbfat0

.PHONY: all kernel userland initramfs disk image iso usb-img repo run run-ahci run-e1000e run-xhci run-usb run-hub run-audio run-smp run-nvme run-iso run-bios font toolchain ports check clean help

all: image

help:
	@echo "Targets: all image kernel userland initramfs disk iso run run-ahci run-iso run-bios font toolchain ports check clean"
	@echo "Options: BUILD_TYPE=debug (default) | BUILD_TYPE=release | FONT_TTF=/path/to/FiraCode.ttf"
	@echo "  font      Regenerate anti-aliased console_font.h (auto-detects Fira Code on Fedora)"
	@echo "  toolchain Build x86_64-eagleos Binutils + GCC + static/shared mlibc + eagled"
	@echo "  ports     Cross-compile dynamic ports (toybox, dash, lua, kilo, tcc + C SDK)"
	@echo "  repo      Build local HTTP .pkg repository at build/repo/ (scripts/build-repo.sh)"
	@echo "  disk      Create a persistent 32 MiB ext2 disk image at build/disk.img"
	@echo "  image     Build kernel, Ring 3 userland, initramfs, and UEFI ESP directory"
	@echo "  iso       Build hybrid BIOS/UEFI bootable ISO (requires xorriso)"
	@echo "  usb-img   Build single-stick 80 MiB UEFI GPT + FAT32 ESP + persistent ext2 USB image"
	@echo "  run       Boot UEFI image in QEMU (VirtIO-blk persistent ext2 disk)"
	@echo "  run-ahci  Boot UEFI image in QEMU with SATA AHCI ICH9 (8086:2922) ext2 disk"
	@echo "  run-e1000e Boot UEFI image in QEMU with SATA AHCI + Intel e1000e (8086:10D3) NIC"
	@echo "  run-xhci   Boot UEFI image in QEMU with xHCI + USB HID + ext2 & FAT32 USB sticks"
	@echo "  run-usb    Boot UEFI directly from single-stick GPT USB image + external FAT32 stick"
	@echo "  run-hub    Boot UEFI from single-stick USB + USB Hub (kbd, mouse, FAT32 behind hub)"
	@echo "  run-audio  Boot UEFI from single-stick USB + Intel HDA Audio (PipeWire/PulseAudio)"
	@echo "  run-smp    Boot UEFI with $(QEMU_SMP) SMP cores (-smp $(QEMU_SMP)) + Intel HDA + xHCI"

font:
	$(PYTHON3) scripts/gen_font.py "$(FONT_TTF)" kernel/drivers/console_font.h

toolchain:
	./toolchain/build-toolchain.sh

ports:
	./ports/build-ports.sh

repo:
	./scripts/build-repo.sh

kernel: $(KERNEL)
userland: $(USER_BINS)
initramfs: $(INITRAMFS)
disk: $(DISK_IMG)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/third_party/uacpi/%.o: third_party/uacpi/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(UACPI_CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.c | $(BUILD)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: %.S | $(BUILD)
	mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(ASFLAGS) -c $< -o $@

$(KERNEL): $(OBJECTS) linker.ld
	$(CC) $(CFLAGS) $(LDFLAGS) $(OBJECTS) -o $@

$(USER_BUILD)/%.o: %.c | $(BUILD)
	mkdir -p $(dir $@)
	$(CC) $(USER_CPPFLAGS) $(USER_CFLAGS) -c $< -o $@

$(USER_BUILD)/%.o: %.S | $(BUILD)
	mkdir -p $(dir $@)
	$(CC) $(USER_CPPFLAGS) $(ASFLAGS) -c $< -o $@

$(USER_LIB): $(LIBC_OBJECTS)
	mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(USER_BUILD)/bin/init: $(USER_BUILD)/userland/init/init.o $(USER_LIB) userland/user.ld
	mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) $< $(USER_LIB) -o $@

$(USER_BUILD)/bin/sh: $(USER_BUILD)/userland/shell/sh.o $(USER_LIB) userland/user.ld
	mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) $< $(USER_LIB) -o $@

$(USER_BUILD)/bin/%: $(USER_BUILD)/userland/coreutils/%.o $(USER_LIB) userland/user.ld
	mkdir -p $(dir $@)
	$(CC) $(USER_CFLAGS) $(USER_LDFLAGS) $< $(USER_LIB) -o $@

$(INITRAMFS): $(INITRAMFS_FILES) $(USER_BINS) | $(BUILD)
	rm -rf $(INITRAMFS_ROOT)
	mkdir -p $(INITRAMFS_ROOT)/bin $(INITRAMFS_ROOT)/rescue $(INITRAMFS_ROOT)/lib $(INITRAMFS_ROOT)/dev $(INITRAMFS_ROOT)/mnt $(INITRAMFS_ROOT)/run
	cp -a initramfs/. $(INITRAMFS_ROOT)/
	cp $(CORE_BIN_PROGS) $(INITRAMFS_ROOT)/bin/
	cp $(USER_BUILD)/bin/sh $(USER_BUILD)/bin/ln $(USER_BUILD)/bin/hello $(RESCUE_PROGS) $(INITRAMFS_ROOT)/rescue/
	@if [ -s "$(INITRAMFS_ROOT)/bin/toybox" ]; then \
	    for cmd in $(TOYBOX_APPLETS); do \
	        ln -f "$(INITRAMFS_ROOT)/bin/toybox" "$(INITRAMFS_ROOT)/bin/$$cmd"; \
	    done; \
	    echo "Linked $$(echo $(TOYBOX_APPLETS) | wc -w) Toybox POSIX applets into /bin/ (static fallbacks in /rescue/)."; \
	else \
	    cp $(RESCUE_PROGS) $(INITRAMFS_ROOT)/bin/; \
	fi
	chmod 0755 $(INITRAMFS_ROOT)/bin/* $(INITRAMFS_ROOT)/rescue/*
	@find $(INITRAMFS_ROOT)/Applications -type f ! -name PKGINFO -exec chmod 0755 {} + 2>/dev/null || true
	@find $(INITRAMFS_ROOT)/lib -maxdepth 1 -type f -name '*.so*' -exec chmod 0755 {} + 2>/dev/null || true
	$(TAR) --format=ustar -cf $@ -C $(INITRAMFS_ROOT) .
	@echo "USTAR initramfs ready: $@"

$(DISK_IMG): | $(BUILD)
	@mkdir -p $(BUILD)/disk-seed/Applications $(BUILD)/disk-seed/var/lib/pkg/installed $(BUILD)/disk-seed/var/lib/pkg/cache
	@if [ -d diskfs ]; then cp -a diskfs/. $(BUILD)/disk-seed/; fi
	@printf "Hello from persistent ext2 storage on EagleOS v0.22.0!\nFiles created in /mnt survive reboots.\n" > $(BUILD)/disk-seed/welcome_ext2.txt
	truncate -s 32M $@
	$(MKFS_EXT2) -q -F -b 4096 -L EAGLE_DISK -d $(BUILD)/disk-seed $@
	@rm -rf $(BUILD)/disk-seed
	@echo "Persistent 32 MiB ext2 disk image created: $@"

image: $(KERNEL) $(INITRAMFS)
	rm -rf $(ESP)
	mkdir -p $(ESP)/EFI/BOOT $(ESP)/boot
	cp third_party/limine/BOOTX64.EFI $(ESP)/EFI/BOOT/BOOTX64.EFI
	cp boot/limine/limine.conf $(ESP)/limine.conf
	cp boot/limine/limine.conf $(ESP)/EFI/BOOT/limine.conf
	cp $(KERNEL) $(ESP)/boot/kernel.elf
	cp $(INITRAMFS) $(ESP)/boot/initramfs.tar
	@echo "UEFI ESP directory ready ($(BUILD_TYPE)): $(ESP)"

$(BUILD)/limine: third_party/limine/limine.c third_party/limine/limine-bios-hdd.h
	$(HOSTCC) -O2 -std=gnu11 -Wall -Wextra $< -o $@

iso: $(KERNEL) $(INITRAMFS) $(BUILD)/limine
	rm -rf $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/EFI/BOOT $(ISO_ROOT)/boot
	cp third_party/limine/BOOTX64.EFI $(ISO_ROOT)/EFI/BOOT/BOOTX64.EFI
	cp third_party/limine/limine-bios.sys $(ISO_ROOT)/limine-bios.sys
	cp third_party/limine/limine-bios-cd.bin $(ISO_ROOT)/boot/limine-bios-cd.bin
	cp third_party/limine/limine-uefi-cd.bin $(ISO_ROOT)/boot/limine-uefi-cd.bin
	cp boot/limine/limine.conf $(ISO_ROOT)/limine.conf
	cp $(KERNEL) $(ISO_ROOT)/boot/kernel.elf
	cp $(INITRAMFS) $(ISO_ROOT)/boot/initramfs.tar
	@command -v xorriso >/dev/null || { echo "xorriso is required to build the ISO."; exit 1; }
	xorriso -as mkisofs -R -r -J \
	    -b boot/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
	    -apm-block-size 2048 --efi-boot boot/limine-uefi-cd.bin -efi-boot-part --efi-boot-image \
	    --protective-msdos-label $(ISO_ROOT) -o $(ISO)
	$(BUILD)/limine bios-install $(ISO)
	@echo "Bootable hybrid ISO created: $(ISO)"

usb-img: image
	$(PYTHON3) scripts/mkbootusb.py --boot-usb "$(MKFS_EXT2)" "$(ESP)" diskfs "$(USB_BOOT_IMG)"

run: image $(DISK_IMG)
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    -drive format=raw,file=fat:rw:$(abspath $(ESP)) \
	    $(QEMU_DISK_ARGS) $(QEMU_NET_ARGS) \
	    -serial stdio -monitor vc

run-ahci: image $(DISK_IMG)
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    -drive format=raw,file=fat:rw:$(abspath $(ESP)) \
	    $(QEMU_AHCI_ARGS) $(QEMU_NET_ARGS) \
	    -serial stdio -monitor vc

run-e1000e: image $(DISK_IMG)
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    -drive format=raw,file=fat:rw:$(abspath $(ESP)) \
	    $(QEMU_AHCI_ARGS) $(QEMU_E1000E_ARGS) \
	    -serial stdio -monitor vc

run-xhci: image $(DISK_IMG)
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	@if [ ! -f "$(BUILD)/usb_test.img" ]; then $(PYTHON3) scripts/mkusbimg.py "$(MKFS_EXT2)" "$(BUILD)/usb_test.img"; fi
	@if [ ! -f "$(USB_FAT32_IMG)" ]; then $(PYTHON3) scripts/mkbootusb.py --fat32-stick "$(USB_FAT32_IMG)"; fi
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    -drive format=raw,file=fat:rw:$(abspath $(ESP)) \
	    $(QEMU_AHCI_ARGS) $(QEMU_E1000E_ARGS) $(QEMU_XHCI_ARGS) \
	    -serial stdio -monitor vc

run-usb: usb-img
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	@if [ ! -f "$(USB_FAT32_IMG)" ]; then $(PYTHON3) scripts/mkbootusb.py --fat32-stick "$(USB_FAT32_IMG)"; fi
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    $(QEMU_E1000E_ARGS) \
	    -device qemu-xhci,id=xhci,p2=8,p3=8 \
	    -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
	    -drive if=none,id=bootusb,file=$(abspath $(USB_BOOT_IMG)),format=raw \
	    -device usb-storage,bus=xhci.0,drive=bootusb,bootindex=1 \
	    -drive if=none,id=extfat,file=$(abspath $(USB_FAT32_IMG)),format=raw \
	    -device usb-storage,bus=xhci.0,drive=extfat \
	    -serial stdio -monitor vc

run-hub: usb-img
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	@if [ ! -f "$(USB_FAT32_IMG)" ]; then $(PYTHON3) scripts/mkbootusb.py --fat32-stick "$(USB_FAT32_IMG)"; fi
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    $(QEMU_E1000E_ARGS) \
	    -device qemu-xhci,id=xhci,p2=8,p3=8 \
	    -drive if=none,id=bootusb,file=$(abspath $(USB_BOOT_IMG)),format=raw \
	    -device usb-storage,bus=xhci.0,port=1,drive=bootusb,bootindex=1 \
	    -device usb-hub,bus=xhci.0,port=2,id=hub0 \
	    -device usb-kbd,bus=xhci.0,port=2.1 \
	    -device usb-mouse,bus=xhci.0,port=2.2 \
	    -blockdev driver=raw,node-name=extfat,file.driver=file,file.filename=$(abspath $(USB_FAT32_IMG)) \
	    -device usb-storage,id=usbstick1,bus=xhci.0,port=2.3,drive=extfat \
	    -serial stdio -monitor vc

run-audio: usb-img
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	@if [ ! -f "$(USB_FAT32_IMG)" ]; then $(PYTHON3) scripts/mkbootusb.py --fat32-stick "$(USB_FAT32_IMG)"; fi
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    $(QEMU_E1000E_ARGS) \
	    -audiodev $(QEMU_AUDIO_DRIVER),id=snd0 -device intel-hda -device hda-duplex,audiodev=snd0 \
	    -device qemu-xhci,id=xhci,p2=8,p3=8 \
	    -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
	    -drive if=none,id=bootusb,file=$(abspath $(USB_BOOT_IMG)),format=raw \
	    -device usb-storage,bus=xhci.0,drive=bootusb,bootindex=1 \
	    -blockdev driver=raw,node-name=extfat,file.driver=file,file.filename=$(abspath $(USB_FAT32_IMG)) \
	    -device usb-storage,id=usbstick1,bus=xhci.0,drive=extfat \
	    -serial stdio -monitor vc

run-smp: usb-img
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	@if [ ! -f "$(USB_FAT32_IMG)" ]; then $(PYTHON3) scripts/mkbootusb.py --fat32-stick "$(USB_FAT32_IMG)"; fi
	@if [ ! -f "$(NVME_TEST_IMG)" ]; then $(PYTHON3) scripts/mkbootusb.py --nvme-test "$(NVME_TEST_IMG)"; fi
	$(QEMU) -machine q35 -smp $(QEMU_SMP) -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    $(QEMU_E1000E_ARGS) \
	    -audiodev $(QEMU_AUDIO_DRIVER),id=snd0 -device intel-hda -device hda-duplex,audiodev=snd0 \
	    -drive if=none,id=nvme0,file=$(abspath $(NVME_TEST_IMG)),format=raw \
	    -device nvme,drive=nvme0,serial=EAGLEOSNVME0 \
	    -device qemu-xhci,id=xhci,p2=8,p3=8 \
	    -device usb-kbd,bus=xhci.0 -device usb-mouse,bus=xhci.0 \
	    -drive if=none,id=bootusb,file=$(abspath $(USB_BOOT_IMG)),format=raw \
	    -device usb-storage,bus=xhci.0,drive=bootusb,bootindex=1 \
	    -blockdev driver=raw,node-name=extfat,file.driver=file,file.filename=$(abspath $(USB_FAT32_IMG)) \
	    -device usb-storage,id=usbstick1,bus=xhci.0,drive=extfat \
	    -serial stdio -monitor vc

run-nvme: run-smp

run-iso: iso $(DISK_IMG)
	@test -n "$(OVMF_CODE)" || { echo "OVMF firmware not found. Install edk2-ovmf/ovmf or set OVMF_CODE=/path/to/OVMF_CODE.fd."; exit 1; }
	$(QEMU) -machine q35 -m 512M -cpu qemu64 -bios "$(OVMF_CODE)" \
	    $(QEMU_VIDEO_ARGS) \
	    -cdrom $(ISO) -boot d $(QEMU_DISK_ARGS) $(QEMU_NET_ARGS) -serial stdio -monitor vc

run-bios: iso $(DISK_IMG)
	$(QEMU) -machine q35 -m 512M -cpu qemu64 $(QEMU_VIDEO_ARGS) -cdrom $(ISO) \
	    -boot d $(QEMU_DISK_ARGS) $(QEMU_NET_ARGS) -serial stdio -monitor vc

check: $(KERNEL) $(USER_BINS)
	@echo "Checking kernel ELF (must have zero unresolved symbols and zero SSE/x87)..."
	readelf -h $(KERNEL) | grep -E 'Class:|Machine:|Entry point'
	@! nm -u $(KERNEL) | grep . || { echo "Unresolved symbols found in kernel."; exit 1; }
	@! objdump -d $(KERNEL) | grep -E '%xmm|%ymm|%mm[0-7]|[[:blank:]](fld|fst)[a-z]*[[:blank:]]' || { echo "Unexpected SSE/x87 instructions in kernel."; exit 1; }
	@echo "Checking Ring 3 userland ELF64 binaries..."
	@for bin in $(USER_BINS); do \
	    ! nm -u "$$bin" | grep . || { echo "Unresolved symbols in $$bin"; exit 1; }; \
	done
	@echo "Kernel and all Ring 3 binaries passed ELF checks."

clean:
	rm -rf $(BUILD)
