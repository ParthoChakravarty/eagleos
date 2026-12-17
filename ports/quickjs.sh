#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

VER="2026-06-04"
TARBALL="quickjs-${VER}.tar.xz"
URL="https://bellard.org/quickjs/${TARBALL}"
SRC="${CACHE_DIR}/quickjs-${VER}"

echo "=== [Port] QuickJS ${VER} (ES2025 JavaScript Runtime -> /mnt/bin/qjs) ==="
if [ ! -f "${CACHE_DIR}/${TARBALL}" ]; then
    echo "[fetch] ${URL}"
    if ! curl -fL --retry 3 "${URL}" -o "${CACHE_DIR}/${TARBALL}.part"; then
        rm -f "${CACHE_DIR}/${TARBALL}.part"
        echo "[fetch] Primary URL unavailable; falling back to GitHub bellard/quickjs archive..."
        TARBALL="quickjs-master.tar.gz"
        port_fetch "https://github.com/bellard/quickjs/archive/refs/heads/master.tar.gz" "${TARBALL}"
        SRC="${CACHE_DIR}/quickjs-master"
    else
        mv "${CACHE_DIR}/${TARBALL}.part" "${CACHE_DIR}/${TARBALL}"
    fi
fi

rm -rf "${SRC}"
tar -xf "${CACHE_DIR}/${TARBALL}" -C "${CACHE_DIR}"
cd "${SRC}"

echo "[host] Building host qjsc bytecode compiler..."
make -j"${JOBS}" qjsc HOST_CC=gcc CC=gcc CONFIG_LTO=

cp -f qjsc "${CACHE_DIR}/qjsc.host"
rm -rf .obj libquickjs.a qjs

python3 - "${SRC}" <<'PYEOF'
import os, sys
src = sys.argv[1]
for fn in ("Makefile", "qjs.c", "quickjs.c", "quickjs-libc.c"):
    fp = os.path.join(src, fn)
    if os.path.isfile(fp):
        s = open(fp, encoding="utf-8").read()
        s = s.replace("#if defined(__GLIBC__)", "#if defined(__GLIBC__) && !defined(__eagleos__)")
        s = s.replace("return malloc_usable_size((void *)ptr);", "return 0;")
        s = s.replace("-rdynamic", "-Wl,--export-dynamic")
        open(fp, "w", encoding="utf-8", newline="\n").write(s)
PYEOF

COMPAT="${CACHE_DIR}/quickjs-compat"
rm -rf "${COMPAT}"
mkdir -p "${COMPAT}/sys"

echo "[cross] Cross-compiling QuickJS qjs for x86_64-eagleos..."
make -j"${JOBS}" qjs \
    HOST_CC=gcc \
    QJSC="${CACHE_DIR}/qjsc.host" \
    CC="${CC}" \
    AR="${AR}" \
    STRIP="${STRIP}" \
    CONFIG_LTO= \
    CFLAGS_OPT="--sysroot=${SYSROOT} -I${COMPAT} -O2 -fPIE -fwrapv -D_GNU_SOURCE -DCONFIG_VERSION=\\\"${VER}\\\"" \
    LDFLAGS="--sysroot=${SYSROOT} -pie -Wl,-z,noexecstack" \
    LIBS="-lm -ldl -lpthread"

port_install_bin "${SRC}/qjs" "${REPO_ROOT}/diskfs/bin/qjs"
echo "[ok] QuickJS ES2025 runtime installed at /mnt/bin/qjs! Try: /mnt/bin/qjs -e 'console.log(6*7)'"
