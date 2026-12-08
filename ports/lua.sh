#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

VER="5.4.7"
TARBALL="lua-${VER}.tar.gz"
SRC="${CACHE_DIR}/lua-${VER}"

echo "=== [Port] Dynamic Lua ${VER} ==="
port_fetch "https://www.lua.org/ftp/${TARBALL}" "${TARBALL}"

rm -rf "${SRC}"
tar -xf "${CACHE_DIR}/${TARBALL}" -C "${CACHE_DIR}"
cd "${SRC}"

make -j"${JOBS}" -C src posix \
    CC="${CC}" \
    AR="${AR} rcu" \
    RANLIB="${RANLIB}" \
    MYCFLAGS="--sysroot=${SYSROOT} -O2 -fPIE -D_setjmp=setjmp -D_longjmp=longjmp" \
    MYLDFLAGS="--sysroot=${SYSROOT} -pie -Wl,-z,noexecstack" \
    MYLIBS="-lm"

port_install_bin "${SRC}/src/lua" "${REPO_ROOT}/diskfs/bin/lua"
