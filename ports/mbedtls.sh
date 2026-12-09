#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

VER="3.6.6"
TARBALL="mbedtls-${VER}.tar.bz2"
URL="https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${VER}/${TARBALL}"
SRC="${CACHE_DIR}/mbedtls-${VER}"

echo "=== [Port] mbedTLS ${VER} LTS (TLS 1.2 + TLS 1.3 -> sysroot + HTTPS fetch/pkg) ==="
port_fetch "${URL}" "${TARBALL}"

rm -rf "${SRC}"
tar -xf "${CACHE_DIR}/${TARBALL}" -C "${CACHE_DIR}"
cd "${SRC}"

# Disable mbedTLS socket/timing wrappers (EagleOS provides custom POSIX send/recv BIOs
# and /dev/urandom ChaCha20 CSPRNG automatically via __unix__).
python3 - "${SRC}/include/mbedtls/mbedtls_config.h" <<'PYEOF'
import sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()
for sym in ("MBEDTLS_NET_C", "MBEDTLS_TIMING_C", "MBEDTLS_HAVE_TIME_DATE"):
    s = s.replace(f"#define {sym}", f"//#define {sym}")
# Keep MBEDTLS_HAVE_TIME and MBEDTLS_HAVE_TIME_DATE enabled for real X.509 expiry checks!
s = s.replace("//#define MBEDTLS_HAVE_TIME_DATE", "#define MBEDTLS_HAVE_TIME_DATE")
open(p, "w", encoding="utf-8", newline="\n").write(s)
PYEOF

make -j"${JOBS}" -C library static \
    CC="${CC}" \
    AR="${AR}" \
    CFLAGS="--sysroot=${SYSROOT} -O2 -fPIE -I${SRC}/include"

mkdir -p "${SYSROOT}/usr/include" "${SYSROOT}/usr/lib"
cp -a "${SRC}/include/mbedtls" "${SYSROOT}/usr/include/"
if [ -d "${SRC}/include/psa" ]; then
    cp -a "${SRC}/include/psa" "${SYSROOT}/usr/include/"
fi
cp -f "${SRC}/library/libmbedcrypto.a" "${SYSROOT}/usr/lib/"
cp -f "${SRC}/library/libmbedx509.a"   "${SYSROOT}/usr/lib/"
cp -f "${SRC}/library/libmbedtls.a"    "${SYSROOT}/usr/lib/"
echo "[ok] Installed libmbedtls.a, libmbedx509.a, libmbedcrypto.a into ${SYSROOT}/usr/lib/"

# Stage Mozilla CA root certificate bundle into both initramfs & diskfs
CA_DEST_INIT="${REPO_ROOT}/initramfs/etc/ssl/certs/ca-certificates.crt"
CA_DEST_DISK="${REPO_ROOT}/diskfs/etc/ssl/certs/ca-certificates.crt"
mkdir -p "$(dirname "${CA_DEST_INIT}")" "$(dirname "${CA_DEST_DISK}")"

HOST_CA=""
for candidate in \
    /etc/pki/tls/certs/ca-bundle.crt \
    /etc/ssl/certs/ca-certificates.crt \
    /etc/ssl/cert.pem; do
    if [ -r "${candidate}" ] && [ -s "${candidate}" ]; then
        HOST_CA="${candidate}"
        break
    fi
done

if [ -n "${HOST_CA}" ]; then
    cp -fL "${HOST_CA}" "${CA_DEST_INIT}"
    cp -fL "${HOST_CA}" "${CA_DEST_DISK}"
    echo "[ok] Staged host CA bundle (${HOST_CA}) -> /etc/ssl/certs/ca-certificates.crt"
else
    port_fetch "https://curl.se/ca/cacert.pem" "cacert.pem"
    cp -f "${CACHE_DIR}/cacert.pem" "${CA_DEST_INIT}"
    cp -f "${CACHE_DIR}/cacert.pem" "${CA_DEST_DISK}"
    echo "[ok] Staged Mozilla CA bundle (cacert.pem) -> /etc/ssl/certs/ca-certificates.crt"
fi

# Recompile /bin/fetch and /bin/pkg with HTTPS/TLS 1.2 + 1.3 enabled!
echo "Rebuilding /bin/fetch and /bin/pkg with HTTPS/TLS (mbedTLS ${VER})..."
"${CC}" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -DEAGLEOS_HAVE_MBEDTLS -fPIE -pie \
    -Wl,-z,noexecstack \
    "${REPO_ROOT}/userland/net/fetch.c" \
    -lmbedtls -lmbedx509 -lmbedcrypto \
    -o "${REPO_ROOT}/initramfs/bin/fetch"
"${STRIP}" --strip-all "${REPO_ROOT}/initramfs/bin/fetch"

"${CC}" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -DEAGLEOS_HAVE_MBEDTLS -fPIE -pie \
    -Wl,-z,noexecstack \
    "${REPO_ROOT}/userland/pkg/pkg.c" \
    -lmbedtls -lmbedx509 -lmbedcrypto \
    -o "${REPO_ROOT}/initramfs/bin/pkg"
"${STRIP}" --strip-all "${REPO_ROOT}/initramfs/bin/pkg"

echo "[ok] HTTPS-enabled /bin/fetch and /bin/pkg ready!"
