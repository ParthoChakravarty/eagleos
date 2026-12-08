#!/usr/bin/env bash
set -Eeuo pipefail
ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
BR_VERSION=2026.08.2
BR_DIR="$ROOT/.cache/buildroot-$BR_VERSION"
OUT="$ROOT/out/buildroot-output"
if [[ ! -f "$BR_DIR/Makefile" || ! -f "$OUT/.config" ]]; then
    echo "Run ./build.sh once before opening menuconfig." >&2
    exit 1
fi
make -C "$BR_DIR" O="$OUT" BR2_EXTERNAL="$ROOT" menuconfig
