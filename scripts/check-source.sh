#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"

for script in "$ROOT/build.sh" "$ROOT/run.sh" "$ROOT/clean.sh" \
              "$ROOT/scripts/build-in-container.sh" "$ROOT/scripts/menuconfig.sh" \
              "$ROOT/scripts/qemu-test.sh" "$ROOT/scripts/flash-usb.sh"; do
    bash -n "$script"
done
for script in "$ROOT/scripts/post-image.sh" "$ROOT/board/eagleos/post-build.sh" \
              "$ROOT/board/eagleos/rootfs-overlay/etc/init.d/rcS" \
              "$ROOT/board/eagleos/rootfs-overlay/etc/init.d/rcK" \
              "$ROOT/board/eagleos/rootfs-overlay/etc/init.d/S99eagleos" \
              "$ROOT/board/eagleos/rootfs-overlay/usr/bin/eagleos-info"; do
    sh -n "$script"
done
python3 -m json.tool "$ROOT/board/eagleos/rootfs-overlay/etc/fastfetch/config.jsonc" >/dev/null

grep -q '^BR2_x86_64=y$' "$ROOT/configs/eagleos_defconfig"
grep -q '^BR2_x86_x86_64=y$' "$ROOT/configs/eagleos_defconfig"
grep -q '^BR2_PACKAGE_NANO=y$' "$ROOT/configs/eagleos_defconfig"
grep -q '^BR2_PACKAGE_EAGLEOS_FASTFETCH=y$' "$ROOT/configs/eagleos_defconfig"
grep -q '^BR2_PACKAGE_HOST_LINUX_HEADERS_CUSTOM_7_3=y$' "$ROOT/configs/eagleos_defconfig"
grep -q '^CONFIG_EFI_STUB=y$' "$ROOT/board/eagleos/linux.fragment"
grep -q '^CONFIG_CMDLINE_BOOL=y$' "$ROOT/board/eagleos/linux.fragment"

for required in     "$ROOT/board/eagleos/rootfs-overlay/usr/share/eagleos/logo.txt"     "$ROOT/board/eagleos/rootfs-overlay/etc/fastfetch/config.jsonc"     "$ROOT/board/eagleos/rootfs-overlay/etc/inittab"     "$ROOT/package/eagleos-fastfetch/eagleos-fastfetch.mk"; do
    [[ -s "$required" ]]
done

echo "EagleOS source checks passed (shell syntax, Fastfetch JSON, required config/files)."
echo "This is a static source check; it does not compile or boot the OS."
