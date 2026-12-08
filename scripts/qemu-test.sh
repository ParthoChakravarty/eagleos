#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${1:-$ROOT/out/buildroot-output/images/eagleos-0.2.0-x86_64-uefi.img}"
RAM="${RAM:-1024}"
CPUS="${CPUS:-2}"

if [[ ! -f "$IMAGE" ]]; then
    echo "EagleOS disk image not found: $IMAGE" >&2
    echo "Build it first with ./build.sh" >&2
    exit 1
fi

for tool in qemu-system-x86_64; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "Missing $tool. On Fedora: sudo dnf install qemu-system-x86-core edk2-ovmf" >&2
        exit 1
    }
done

find_first() {
    for candidate in "$@"; do
        [[ -f "$candidate" ]] && { printf '%s\n' "$candidate"; return 0; }
    done
    return 1
}

OVMF_CODE="${OVMF_CODE:-$(find_first \
    /usr/share/edk2/ovmf/OVMF_CODE.fd \
    /usr/share/OVMF/OVMF_CODE_4M.fd \
    /usr/share/OVMF/OVMF_CODE.fd \
    /usr/share/qemu/OVMF_CODE.fd || true)}"
OVMF_VARS_TEMPLATE="${OVMF_VARS_TEMPLATE:-$(find_first \
    /usr/share/edk2/ovmf/OVMF_VARS.fd \
    /usr/share/OVMF/OVMF_VARS_4M.fd \
    /usr/share/OVMF/OVMF_VARS.fd \
    /usr/share/qemu/OVMF_VARS.fd || true)}"

if [[ -z "$OVMF_CODE" || -z "$OVMF_VARS_TEMPLATE" ]]; then
    echo "Could not locate OVMF firmware. Install edk2-ovmf (Fedora) or ovmf (Debian/Ubuntu)." >&2
    exit 1
fi

VARS_DIR="$ROOT/out/qemu"
mkdir -p "$VARS_DIR"
OVMF_VARS="$VARS_DIR/OVMF_VARS.fd"
# Always start from a clean variables store; stale Boot#### entries can point
# at a previous image or disk layout.
cp "$OVMF_VARS_TEMPLATE" "$OVMF_VARS"

if [[ -r /dev/kvm && -w /dev/kvm ]]; then
    ACCEL_ARGS=(-enable-kvm -cpu host)
else
    ACCEL_ARGS=(-accel tcg -cpu max)
fi

DISPLAY_ARGS=(-display none)
if [[ -n "${QEMU_DISPLAY:-}" ]]; then
    DISPLAY_ARGS=(-display "$QEMU_DISPLAY")
fi

printf 'Booting EagleOS in QEMU/OVMF (UEFI)\nImage: %s\nMemory: %s MiB\n' "$IMAGE" "$RAM"
exec qemu-system-x86_64 \
    -machine q35 \
    "${ACCEL_ARGS[@]}" \
    -m "$RAM" -smp "$CPUS" \
    -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE" \
    -drive if=pflash,format=raw,file="$OVMF_VARS" \
    -device ahci,id=ahci \
    -drive if=none,id=eagleos,format=raw,snapshot=on,file="$IMAGE" \
    -device ide-hd,drive=eagleos,bus=ahci.0 \
    -boot order=c,strict=on \
    -net none \
    -device virtio-vga \
    "${DISPLAY_ARGS[@]}" -serial stdio -monitor none -no-reboot
