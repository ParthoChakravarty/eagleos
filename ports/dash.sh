#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

VER="0.5.12"
TARBALL="dash-${VER}.tar.gz"
SRC="${CACHE_DIR}/dash-${VER}"

echo "=== [Port] Dynamic Dash ${VER} ==="
port_fetch "http://gondor.apana.org.au/~herbert/dash/files/${TARBALL}" "${TARBALL}"

rm -rf "${SRC}"
tar -xf "${CACHE_DIR}/${TARBALL}" -C "${CACHE_DIR}"
cd "${SRC}"

for cf in $(find . -name config.sub); do
    if ! grep -q "eagleos" "${cf}"; then
        sed -i 's/haiku\*/haiku* | eagleos*/g' "${cf}"
    fi
done

CC="${CC}" \
CC_FOR_BUILD="gcc" \
CFLAGS="--sysroot=${SYSROOT} -O2 -fPIE" \
LDFLAGS="--sysroot=${SYSROOT} -pie -Wl,-z,noexecstack" \
./configure \
    --host="${TARGET}" \
    --prefix=/usr

# Prevent config.h from clobbering mlibc's struct dirent64 / readdir64
sed -i '/#define dirent64 /d; /#define readdir64 /d' config.h

make -j"${JOBS}" CC_FOR_BUILD=gcc

port_install_bin "${SRC}/src/dash" "${REPO_ROOT}/diskfs/bin/dash"
