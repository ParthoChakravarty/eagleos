#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

echo "=== [Port] Dynamic Kilo Text Editor ==="
port_fetch "https://raw.githubusercontent.com/antirez/kilo/master/kilo.c" "kilo.c"

"${CC}" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -Wno-unused-parameter -fPIE -pie \
    -Wl,-z,noexecstack \
    "${CACHE_DIR}/kilo.c" -o "${CACHE_DIR}/kilo"

port_install_bin "${CACHE_DIR}/kilo" "${REPO_ROOT}/diskfs/bin/kilo"
