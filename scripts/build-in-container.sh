#!/usr/bin/env bash
set -Eeuo pipefail

PROJECT_DIR=/work
CACHE_DIR="$PROJECT_DIR/.cache"
DOWNLOAD_DIR="$CACHE_DIR/downloads"
BUILDROOT_VERSION=2026.08.2
BUILDROOT_DIR="$CACHE_DIR/buildroot-$BUILDROOT_VERSION"
OUTPUT_DIR="$PROJECT_DIR/out/buildroot-output"
BUILDROOT_TARBALL="$DOWNLOAD_DIR/buildroot-$BUILDROOT_VERSION.tar.xz"
BUILDROOT_URL="https://buildroot.org/downloads/buildroot-$BUILDROOT_VERSION.tar.xz"
JOBS="${JOBS:-2}"

mkdir -p "$DOWNLOAD_DIR" "$CACHE_DIR/home"
export HOME="$CACHE_DIR/home"

if [[ ! -d "$BUILDROOT_DIR" ]]; then
    if [[ ! -s "$BUILDROOT_TARBALL" ]]; then
        echo "==> Downloading Buildroot $BUILDROOT_VERSION"
        curl --fail --location --retry 3 --output "$BUILDROOT_TARBALL" "$BUILDROOT_URL"
    fi
    echo "==> Extracting Buildroot"
    tar -C "$CACHE_DIR" -xf "$BUILDROOT_TARBALL"
fi

if [[ ! -f "$BUILDROOT_DIR/Makefile" ]]; then
    echo "Buildroot source tree is incomplete: $BUILDROOT_DIR" >&2
    exit 1
fi

if [[ ! -f "$OUTPUT_DIR/.config" ]]; then
    echo "==> Creating EagleOS Buildroot configuration"
    make -C "$BUILDROOT_DIR" \
        O="$OUTPUT_DIR" \
        BR2_EXTERNAL="$PROJECT_DIR" \
        BR2_DL_DIR="$DOWNLOAD_DIR" \
        eagleos_defconfig
else
    echo "==> Updating existing EagleOS Buildroot configuration"
    # Existing output/.config files may predate the correct 7.3.x kernel
    # header-series selection. Migrate them before olddefconfig so that
    # Buildroot's strict header-version check expects 7.3.x, not 2.6.x.
    sed -i \
        -e '/^BR2_PACKAGE_HOST_LINUX_HEADERS_CUSTOM_7_3=/d' \
        -e '/^# BR2_PACKAGE_HOST_LINUX_HEADERS_CUSTOM_7_3 is not set$/d' \
        "$OUTPUT_DIR/.config"
    printf '\nBR2_PACKAGE_HOST_LINUX_HEADERS_CUSTOM_7_3=y\n' >> "$OUTPUT_DIR/.config"

    make -C "$BUILDROOT_DIR" \
        O="$OUTPUT_DIR" \
        BR2_EXTERNAL="$PROJECT_DIR" \
        BR2_DL_DIR="$DOWNLOAD_DIR" \
        olddefconfig
fi

echo "==> Building EagleOS (parallel jobs: $JOBS)"
make -C "$BUILDROOT_DIR" \
    O="$OUTPUT_DIR" \
    BR2_EXTERNAL="$PROJECT_DIR" \
    BR2_DL_DIR="$DOWNLOAD_DIR" \
    -j"$JOBS"

echo
echo "Build complete. Main output:"
echo "  $OUTPUT_DIR/images/eagleos-0.2.0-x86_64-uefi.img"
echo "Test it with: ./scripts/qemu-test.sh"
