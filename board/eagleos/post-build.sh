#!/bin/sh
set -eu
TARGET_DIR="$1"

# Fail early if the required console programs did not make it into the rootfs.
[ -x "$TARGET_DIR/usr/bin/fastfetch" ] || {
    echo "EagleOS: fastfetch was not installed in the target rootfs" >&2
    exit 1
}
[ -x "$TARGET_DIR/bin/busybox" ] || {
    echo "EagleOS: BusyBox was not installed in the target rootfs" >&2
    exit 1
}
[ -x "$TARGET_DIR/usr/bin/nano" ] || [ -x "$TARGET_DIR/bin/nano" ] || {
    echo "EagleOS: nano was not installed in the target rootfs" >&2
    exit 1
}

mkdir -p "$TARGET_DIR/usr/share/eagleos" "$TARGET_DIR/etc/fastfetch"
chmod 0755 "$TARGET_DIR/etc/init.d/rcS" "$TARGET_DIR/etc/init.d/rcK" \
    "$TARGET_DIR/etc/init.d/S99eagleos" "$TARGET_DIR/usr/bin/eagleos-info"
