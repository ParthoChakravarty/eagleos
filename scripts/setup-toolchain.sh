#!/usr/bin/env bash
set -euo pipefail

# Carry over your local x86_64-eagleos toolchain (or downloaded GCC/Binutils sources)
# from a previous EagleOS directory into this release tree.
#
# Usage:
#   ./scripts/setup-toolchain.sh <path-to-previous-eagleos-dir>
#   ./scripts/setup-toolchain.sh --reuse-sources <path-to-previous-eagleos-dir>
#
# Use --reuse-sources when upgrading into Phase 9.2 (one-time relocatable + dynamic GCC rebuild)
# so build-toolchain.sh reuses your existing Binutils/GCC tarballs without re-downloading.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NEW_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
TARGET="x86_64-eagleos"

MODE="link"
if [ "${1:-}" = "--reuse-sources" ]; then
    MODE="sources"
    shift
fi

if [ $# -lt 1 ]; then
    echo "Usage: $0 [--reuse-sources] <path-to-previous-eagleos-dir>" >&2
    exit 1
fi

OLD_ROOT="$(cd "$1" && pwd)"
OLD_TC="${OLD_ROOT}/toolchain"
NEW_TC="${NEW_ROOT}/toolchain"
mkdir -p "${NEW_TC}/src"

if [ "${MODE}" = "sources" ]; then
    for item in binutils-2.43.1 binutils-2.43.1.tar.xz gcc-14.4.0 gcc-14.4.0.tar.xz; do
        if [ -e "${OLD_TC}/src/${item}" ] && [ ! -e "${NEW_TC}/src/${item}" ]; then
            cp -a "${OLD_TC}/src/${item}" "${NEW_TC}/src/${item}"
            echo "[ok] Reused toolchain/src/${item}"
        fi
    done
    echo ""
    echo "Now run the one-time Phase 9.2 relocatable + dynamic toolchain build:"
    echo "  ./toolchain/build-toolchain.sh --from=1"
    exit 0
fi

REAL_PREFIX="$(readlink -f "${OLD_TC}/prefix")"
if [ ! -x "${REAL_PREFIX}/bin/${TARGET}-gcc" ]; then
    echo "Error: ${REAL_PREFIX}/bin/${TARGET}-gcc not found." >&2
    exit 1
fi

# Check whether this prefix already has a relocatable internal sysroot (Phase 9.2+)
if [ -d "${REAL_PREFIX}/sysroot/usr/lib" ] && [ -f "${REAL_PREFIX}/sysroot/usr/lib/ld.so" ]; then
    ln -sfn "${REAL_PREFIX}" "${NEW_TC}/prefix"
    echo "[ok] Linked relocatable Phase 9.2+ toolchain/prefix -> ${REAL_PREFIX}"
    echo "     Active sysroot: $("${NEW_TC}/prefix/bin/${TARGET}-gcc" -print-sysroot)"
    echo ""
    echo "Next steps:"
    echo "  ./toolchain/build-toolchain.sh --from=5"
    echo "  make disk && make && make check && make run"
else
    echo "Note: ${OLD_ROOT} uses a pre-9.2 static-only GCC (no crtbeginS.o / internal sysroot)."
    echo "Run this to reuse your downloaded GCC/Binutils sources and perform the one-time 9.2 rebuild:"
    echo "  ./scripts/setup-toolchain.sh --reuse-sources "${OLD_ROOT}""
    echo "  ./toolchain/build-toolchain.sh --from=1"
    exit 1
fi
