#!/bin/sh
# Build and verify a GPT/FAT32 UEFI disk containing the Linux EFI-stub kernel.
# The FAT filesystem is formatted directly at the ESP's byte offset in the disk
# image; this avoids creating a separate filesystem image and copying it later.
set -eu

: "${BINARIES_DIR:?Buildroot did not set BINARIES_DIR}"
: "${BUILD_DIR:?Buildroot did not set BUILD_DIR}"

KERNEL="$BINARIES_DIR/bzImage"
IMAGE="$BINARIES_DIR/eagleos-0.2.0-x86_64-uefi.img"
SECTOR_SIZE=512
ESP_START=2048                 # 1 MiB alignment
ESP_SECTORS=262144              # 128 MiB
TOTAL_SECTORS=266240            # 130 MiB
ESP_OFFSET=$((ESP_START * SECTOR_SIZE))
MTOOLS_IMAGE="${IMAGE}@@${ESP_OFFSET}"
VERIFY_FILE="$BINARIES_DIR/.eagleos-bootx64-verify"

if [ ! -s "$KERNEL" ]; then
    echo "EagleOS: expected kernel image not found: $KERNEL" >&2
    exit 1
fi

for tool in truncate sfdisk mkfs.vfat mformat mmd mcopy mdir cmp; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "EagleOS: missing host tool '$tool' (install util-linux, dosfstools and mtools)" >&2
        exit 1
    }
done

# Do not build an ESP from a kernel that is missing the EFI-stub support.
KERNEL_CONFIG=""
for candidate in "$BUILD_DIR"/linux-*/.config; do
    if [ -f "$candidate" ]; then
        KERNEL_CONFIG="$candidate"
        break
    fi
done
if [ -z "$KERNEL_CONFIG" ] || ! grep -q '^CONFIG_EFI_STUB=y$' "$KERNEL_CONFIG"; then
    echo "EagleOS: CONFIG_EFI_STUB=y is missing from the built Linux kernel config." >&2
    echo "Check board/eagleos/linux.fragment and rebuild the Linux kernel." >&2
    exit 1
fi

rm -f "$IMAGE" "$VERIFY_FILE"
truncate -s "$((TOTAL_SECTORS * SECTOR_SIZE))" "$IMAGE"

# Use sfdisk's named-field syntax so the ESP type and GPT name cannot be
# confused with the fourth positional 'bootable' field.
sfdisk "$IMAGE" <<PARTITIONS
label: gpt
label-id: 4A2B91E0-0B42-4C9A-9B21-4541474C4502
unit: sectors
first-lba: 2048
last-lba: $((TOTAL_SECTORS - 34))
start=$ESP_START, size=$ESP_SECTORS, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="EagleOS-ESP"
PARTITIONS

sfdisk --verify "$IMAGE"

# Format the partition in-place within the disk image and populate the UEFI
# removable-media fallback path required for x86_64 systems.
mformat -i "$MTOOLS_IMAGE" -F -v EAGLEOS ::
mmd -i "$MTOOLS_IMAGE" ::/EFI
mmd -i "$MTOOLS_IMAGE" ::/EFI/BOOT
mcopy -i "$MTOOLS_IMAGE" "$KERNEL" ::/EFI/BOOT/BOOTX64.EFI

# Read the file back and compare it with bzImage. This catches offset/path
# mistakes before an image that cannot boot is handed to the user.
mcopy -i "$MTOOLS_IMAGE" ::/EFI/BOOT/BOOTX64.EFI "$VERIFY_FILE"
cmp -s "$KERNEL" "$VERIFY_FILE" || {
    echo "EagleOS: EFI file verification failed after writing the ESP." >&2
    rm -f "$VERIFY_FILE"
    exit 1
}
rm -f "$VERIFY_FILE"

cp "$KERNEL" "$BINARIES_DIR/BOOTX64.EFI"
sync

printf '\nEagleOS UEFI image created and verified:\n  %s\n' "$IMAGE"
printf '\nEFI files on the ESP:\n'
mdir -i "$MTOOLS_IMAGE" ::/EFI/BOOT
printf '\nGPT layout:\n'
sfdisk --dump "$IMAGE"
printf '\nKernel image:\n'
ls -lh "$KERNEL" "$IMAGE"
