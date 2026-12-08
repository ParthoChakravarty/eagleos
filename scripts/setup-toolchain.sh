#!/usr/bin/env bash
set -euo pipefail

# Carry over your local x86_64-eagleos toolchain (or downloaded GCC/Binutils sources)
# into this EagleOS release tree.
#
# Usage:
#   ./scripts/setup-toolchain.sh                                   # Auto-detect ~/.local/eagleos-toolchain
#   ./scripts/setup-toolchain.sh <path-to-previous-eagleos-dir>    # Link from a previous eagleos tree or prefix
#   ./scripts/setup-toolchain.sh --reuse-sources <previous-dir>    # Copy Binutils/GCC tarballs for fresh rebuild

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NEW_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
NEW_TC="${NEW_ROOT}/toolchain"
TARGET="x86_64-eagleos"
DEFAULT_LOCAL_TC="${HOME}/.local/eagleos-toolchain"

MODE="link"
if [ "${1:-}" = "--reuse-sources" ]; then
    MODE="sources"
    shift
fi

mkdir -p "${NEW_TC}/src"

if [ "${MODE}" = "sources" ]; then
    if [ $# -lt 1 ]; then
        echo "Usage: $0 --reuse-sources <path-to-previous-eagleos-dir>" >&2
        exit 1
    fi
    OLD_ROOT="$(cd "$1" && pwd)"
    OLD_TC="${OLD_ROOT}/toolchain"
    for item in binutils-2.43.1 binutils-2.43.1.tar.xz gcc-14.4.0 gcc-14.4.0.tar.xz; do
        if [ -e "${OLD_TC}/src/${item}" ] && [ ! -e "${NEW_TC}/src/${item}" ]; then
            cp -a "${OLD_TC}/src/${item}" "${NEW_TC}/src/${item}"
            echo "[ok] Reused toolchain/src/${item}"
        fi
    done
    echo ""
    echo "Now run: ./toolchain/build-toolchain.sh --from=1"
    exit 0
fi

CANDIDATE=""
if [ $# -ge 1 ]; then
    ARG_PATH="$(cd "$1" 2>/dev/null && pwd || printf '%s' "$1")"
    if [ -d "${ARG_PATH}/toolchain" ] || [ -L "${ARG_PATH}/toolchain/prefix" ]; then
        CANDIDATE="${ARG_PATH}/toolchain/prefix"
    else
        CANDIDATE="${ARG_PATH}"
    fi
elif [ -d "${DEFAULT_LOCAL_TC}" ]; then
    CANDIDATE="${DEFAULT_LOCAL_TC}"
else
    echo "Usage: $0 [--reuse-sources] [path-to-previous-eagleos-dir | path-to-toolchain-prefix]" >&2
    echo "Tip: Move your built toolchain/prefix to ${DEFAULT_LOCAL_TC} once for zero-arg auto-detection." >&2
    exit 1
fi

if [ -L "${CANDIDATE}" ] && [ ! -e "${CANDIDATE}" ]; then
    BROKEN_TARGET="$(readlink "${CANDIDATE}" || true)"
    echo "Error: ${CANDIDATE} is a broken symlink -> ${BROKEN_TARGET}" >&2
    echo "       The target directory was moved or deleted." >&2
    if [ -x "${DEFAULT_LOCAL_TC}/bin/${TARGET}-gcc" ]; then
        echo "       Found a working toolchain at ${DEFAULT_LOCAL_TC}; using it instead." >&2
        CANDIDATE="${DEFAULT_LOCAL_TC}"
    else
        echo "       Run './toolchain/build-toolchain.sh' to build a fresh toolchain, or point to a valid prefix." >&2
        exit 1
    fi
fi

REAL_PREFIX="$(readlink -f "${CANDIDATE}" 2>/dev/null || true)"
if [ -z "${REAL_PREFIX}" ] || [ ! -x "${REAL_PREFIX}/bin/${TARGET}-gcc" ]; then
    echo "Error: ${TARGET}-gcc not found under '${CANDIDATE}' (resolved: '${REAL_PREFIX:-none}')." >&2
    echo "       Run './toolchain/build-toolchain.sh' to build a fresh cross-toolchain." >&2
    exit 1
fi

if [ -d "${REAL_PREFIX}/sysroot/usr/lib" ] && [ -f "${REAL_PREFIX}/sysroot/usr/lib/ld.so" ]; then
    # Remove any accidental empty directory so ln -sfn replaces it cleanly
    if [ -d "${NEW_TC}/prefix" ] && [ ! -L "${NEW_TC}/prefix" ]; then
        rmdir "${NEW_TC}/prefix" 2>/dev/null || {
            echo "Error: ${NEW_TC}/prefix is a non-empty real directory. Remove it first if you want to symlink." >&2
            exit 1
        }
    fi
    ln -sfn "${REAL_PREFIX}" "${NEW_TC}/prefix"
    echo "[ok] Linked relocatable toolchain/prefix -> ${REAL_PREFIX}"
    echo "     Active sysroot: $("${NEW_TC}/prefix/bin/${TARGET}-gcc" -print-sysroot)"
    echo ""
    echo "Next steps:"
    echo "  ./toolchain/build-toolchain.sh --from=5"
    echo "  make repo && make && make check && make run-smp"
else
    echo "Error: ${REAL_PREFIX} does not contain a relocatable dynamic sysroot (missing sysroot/usr/lib/ld.so)." >&2
    echo "       Run './toolchain/build-toolchain.sh --from=1' to rebuild." >&2
    exit 1
fi
