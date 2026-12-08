#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

VER="2.13.3"
TARBALL="freetype-${VER}.tar.xz"
SRC="${CACHE_DIR}/freetype-${VER}"

echo "=== [Port] FreeType ${VER} (static library -> sysroot) ==="
port_fetch "https://download.savannah.gnu.org/releases/freetype/${TARBALL}" "${TARBALL}"

rm -rf "${SRC}"
tar -xf "${CACHE_DIR}/${TARBALL}" -C "${CACHE_DIR}"
cd "${SRC}"

./configure \
    --host="${TARGET}" \
    --prefix=/usr \
    --enable-static \
    --disable-shared \
    --without-zlib \
    --without-bzip2 \
    --without-png \
    --without-harfbuzz \
    --without-brotli \
    CC="${CC}" \
    AR="${AR}" \
    RANLIB="${RANLIB}" \
    CFLAGS="--sysroot=${SYSROOT} -O2 -fPIC"

make -j"${JOBS}"
make DESTDIR="${SYSROOT}" install
echo "[ok] Installed FreeType ${VER} into ${SYSROOT}/usr/lib/libfreetype.a"
