#!/usr/bin/env bash
set -euo pipefail

# Regenerate the verified 33-applet EagleOS v0.9.0-9.2 Toybox .config and build static toybox.
# Usage:
#   ./scripts/reconfigure-toybox.sh [path-to-toybox-0.8.15]

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
TOYBOX_DIR="${1:-${REPO_ROOT}/toybox-0.8.15}"

if [ ! -d "${TOYBOX_DIR}" ]; then
    echo "Toybox directory not found: ${TOYBOX_DIR}" >&2
    exit 1
fi

cd "${TOYBOX_DIR}"
make allnoconfig

for sym in \
    CONFIG_TOYBOX CONFIG_TOYBOX_HELP CONFIG_TOYBOX_HELP_DASHDASH \
    CONFIG_TOYBOX_FLOAT CONFIG_TOYBOX_FORK \
    CONFIG_BASENAME CONFIG_CAT CONFIG_CMP CONFIG_CUT CONFIG_DATE CONFIG_DIRNAME \
    CONFIG_ECHO CONFIG_ENV CONFIG_FALSE CONFIG_GREP CONFIG_HEAD CONFIG_HELP \
    CONFIG_LS CONFIG_MKDIR CONFIG_OD CONFIG_PRINTF CONFIG_PWD CONFIG_RM \
    CONFIG_RMDIR CONFIG_SED CONFIG_SEQ CONFIG_SLEEP CONFIG_SORT CONFIG_SORT_FLOAT \
    CONFIG_STRINGS CONFIG_TAIL CONFIG_TEE CONFIG_TEST CONFIG_TRUE CONFIG_UNAME \
    CONFIG_UNIQ CONFIG_WC CONFIG_XARGS CONFIG_YES; do
    sed -i "s/^# ${sym} is not set/${sym}=y/" .config
done

yes "" | make oldconfig

rm -f toybox generated/unstripped/toybox
TC_BIN="${REPO_ROOT}/toolchain/prefix/bin"
[ -x "${REPO_ROOT}/toolchain/bin/x86_64-eagleos-gcc" ] && TC_BIN="${REPO_ROOT}/toolchain/bin"
CROSS_COMPILE="${TC_BIN}/x86_64-eagleos-" \
CC=gcc \
HOSTCC=gcc \
SYSROOT_DIR="${REPO_ROOT}/toolchain/prefix/sysroot"
[ -d "${SYSROOT_DIR}" ] || SYSROOT_DIR="${REPO_ROOT}/toolchain/sysroot"
CFLAGS="-O2 -D_GNU_SOURCE --sysroot=${SYSROOT_DIR}" \
LDFLAGS="--static" \
make

cp -f toybox "${REPO_ROOT}/initramfs/bin/toybox"
echo "Installed updated toybox -> ${REPO_ROOT}/initramfs/bin/toybox"
