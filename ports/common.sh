#!/usr/bin/env bash
set -euo pipefail

PORTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${PORTS_DIR}/.." && pwd)"
TARGET="x86_64-eagleos"
PREFIX="${REPO_ROOT}/toolchain/prefix"
SYSROOT="${PREFIX}/sysroot"
CACHE_DIR="${PORTS_DIR}/.cache"
JOBS="${JOBS:-$(nproc)}"

if [ ! -x "${PREFIX}/bin/${TARGET}-gcc" ]; then
    echo "Error: ${PREFIX}/bin/${TARGET}-gcc not found." >&2
    echo "Run ./scripts/setup-toolchain.sh <previous-eagleos> or ./toolchain/build-toolchain.sh first." >&2
    exit 1
fi

if [ ! -f "${SYSROOT}/usr/lib/libc.so" ] || [ ! -f "${SYSROOT}/usr/lib/ld.so" ]; then
    echo "Error: shared mlibc (${SYSROOT}/usr/lib/libc.so) not found." >&2
    echo "Run ./toolchain/build-toolchain.sh --from=5 first." >&2
    exit 1
fi

export PATH="${PREFIX}/bin:${PATH}"
export CC="${PREFIX}/bin/${TARGET}-gcc"
export CXX="${PREFIX}/bin/${TARGET}-g++"
export AR="${PREFIX}/bin/${TARGET}-ar"
export RANLIB="${PREFIX}/bin/${TARGET}-ranlib"
export STRIP="${PREFIX}/bin/${TARGET}-strip"
export LD="${PREFIX}/bin/${TARGET}-ld"
export EAGLE_CFLAGS="--sysroot=${SYSROOT} -O2 -fPIE"
export EAGLE_LDFLAGS="--sysroot=${SYSROOT} -pie -Wl,-z,noexecstack"

mkdir -p "${CACHE_DIR}" "${REPO_ROOT}/initramfs/bin" "${REPO_ROOT}/diskfs/bin"

port_fetch() {
    local url="$1"
    local filename="$2"
    local dest="${CACHE_DIR}/${filename}"
    if [ ! -f "${dest}" ]; then
        echo "[fetch] ${url}"
        curl -fL --retry 3 "${url}" -o "${dest}.part"
        mv "${dest}.part" "${dest}"
    fi
}

port_install_bin() {
    local src="$1"
    local dst="$2"
    mkdir -p "$(dirname "${dst}")"
    cp -f "${src}" "${dst}"
    "${STRIP}" --strip-all "${dst}"
    chmod 0755 "${dst}"
    local sz
    sz="$(stat -c%s "${dst}")"
    echo "[ok] Installed dynamic $(basename "${dst}") -> ${dst} (${sz} bytes)"
}
