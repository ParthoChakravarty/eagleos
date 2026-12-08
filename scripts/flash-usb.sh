#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${IMAGE:-$ROOT/out/buildroot-output/images/eagleos-0.2.0-x86_64-uefi.img}"
DEVICE="${1:-}"

if [[ $EUID -ne 0 ]]; then
    echo "Run with sudo: sudo $0 /dev/sdX" >&2
    exit 1
fi
if [[ ! -f "$IMAGE" ]]; then
    echo "Image not found: $IMAGE (build EagleOS first)" >&2
    exit 1
fi

if [[ -z "$DEVICE" ]]; then
    echo "Removable block devices:"
    lsblk -dpno NAME,RM,TRAN,SIZE,MODEL | awk '$2 == 1 || $3 == "usb"'
    read -r -p "Whole USB device (example /dev/sdb): " DEVICE
fi

if [[ ! -b "$DEVICE" ]]; then
    echo "Not a block device: $DEVICE" >&2
    exit 1
fi
if [[ "$(lsblk -dnro TYPE "$DEVICE")" != disk ]]; then
    echo "Choose the whole disk, not a partition: $DEVICE" >&2
    exit 1
fi
TRAN="$(lsblk -dnro TRAN "$DEVICE" | tr -d '[:space:]')"
RM="$(lsblk -dnro RM "$DEVICE" | tr -d '[:space:]')"
if [[ "$TRAN" != usb && "$RM" != 1 ]]; then
    echo "Safety stop: $DEVICE is not identified as removable USB storage (TRAN=$TRAN RM=$RM)." >&2
    echo "This script will not write to an internal disk." >&2
    exit 1
fi
if lsblk -nrpo MOUNTPOINT "$DEVICE" | grep -q '[^[:space:]]'; then
    echo "Unmount all mounted partitions on $DEVICE first." >&2
    exit 1
fi

IMAGE_BYTES="$(stat -c %s "$IMAGE")"
DEVICE_BYTES="$(blockdev --getsize64 "$DEVICE")"
if (( DEVICE_BYTES < IMAGE_BYTES )); then
    echo "USB device is too small: need $IMAGE_BYTES bytes, have $DEVICE_BYTES." >&2
    exit 1
fi

echo
echo "ABOUT TO ERASE:"
lsblk -o NAME,PATH,SIZE,MODEL,TRAN,TYPE "$DEVICE"
echo "Image: $IMAGE"
read -r -p "Type exactly 'ERASE $DEVICE' to continue: " CONFIRM
if [[ "$CONFIRM" != "ERASE $DEVICE" ]]; then
    echo "Cancelled."
    exit 1
fi

dd if="$IMAGE" of="$DEVICE" bs=4M status=progress conv=fsync
sync
echo "EagleOS USB written. Use the Dell F12 menu and select the UEFI USB entry."
