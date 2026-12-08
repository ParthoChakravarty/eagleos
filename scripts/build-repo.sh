#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
OUT_DIR="${REPO_ROOT}/build/repo"
STAGE_DIR="${REPO_ROOT}/build/repo-stage"
PKG_HOST="${REPO_ROOT}/build/pkg-host"
DEMO_VER="${DEMO_VER:-1.0.0}"

echo "=== Building host pkg packager -> ${PKG_HOST} ==="
mkdir -p "${REPO_ROOT}/build"
gcc -O2 -Wall -Wextra -Werror "${REPO_ROOT}/userland/pkg/pkg.c" -o "${PKG_HOST}"

rm -rf "${OUT_DIR}" "${STAGE_DIR}"
mkdir -p "${OUT_DIR}" "${STAGE_DIR}"

INDEX_FILE="${OUT_DIR}/INDEX.toml"
cat > "${INDEX_FILE}" <<'EOF'
# EagleOS v0.13.0-13.1 Package Repository Index
format = "eagleos-repo-v1"
arch = "x86_64"
EOF

add_to_index() {
    local name="$1" ver="$2" ptype="$3" desc="$4" fname="$5" bundle="$6" deps="$7"
    local fsize
    fsize="$(stat -c%s "${OUT_DIR}/${fname}")"
    {
        echo ""
        echo "[[package]]"
        echo "name = \"${name}\""
        echo "version = \"${ver}\""
        echo "type = \"${ptype}\""
        echo "arch = \"x86_64\""
        echo "description = \"${desc}\""
        echo "filename = \"${fname}\""
        if [ -n "${bundle}" ]; then
            echo "bundle = \"${bundle}\""
        fi
        echo "size = ${fsize}"
        echo "requires = [${deps}]"
    } >> "${INDEX_FILE}"
}

pack_cli_bin() {
    local name="$1" ver="$2" desc="$3" bin_path="$4" deps="$5"
    if [ ! -f "${bin_path}" ]; then
        echo "[skip] ${name} (${bin_path} not present)"
        return
    fi
    local m="${STAGE_DIR}/${name}.toml"
    cat > "${m}" <<EOF
format = "eagleos-pkg-v1"
[package]
name = "${name}"
version = "${ver}"
type = "cli"
description = "${desc}"
arch = "x86_64"
[entry]
binary = "${bin_path}"
[dependencies]
requires = [${deps}]
EOF
    local fname="${name}-${ver}.pkg"
    "${PKG_HOST}" build "${m}" -o "${OUT_DIR}/${fname}"
    add_to_index "${name}" "${ver}" "cli" "${desc}" "${fname}" "" "${deps}"
}

# 1. Sample HelloApp.app bundle + dependency demo
HELLOAPP_BIN="${REPO_ROOT}/build/helloapp"
if [ -x "${REPO_ROOT}/toolchain/prefix/bin/x86_64-eagleos-gcc" ]; then
    SYSROOT="${REPO_ROOT}/toolchain/prefix/sysroot"
    "${REPO_ROOT}/toolchain/prefix/bin/x86_64-eagleos-gcc" --sysroot="${SYSROOT}" \
        -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        -I"${REPO_ROOT}/include" \
        "${REPO_ROOT}/userland/examples/helloapp.c" -leagleui -o "${HELLOAPP_BIN}"
    "${REPO_ROOT}/toolchain/prefix/bin/x86_64-eagleos-strip" --strip-all "${HELLOAPP_BIN}"

    cat > "${STAGE_DIR}/helloapp-icon.txt" <<'EOF'
[EagleOS HelloApp.app placeholder icon asset]
EOF
    cat > "${STAGE_DIR}/helloapp.toml" <<EOF
format = "eagleos-pkg-v1"
[package]
name = "helloapp"
version = "${DEMO_VER}"
type = "app"
bundle = "HelloApp.app"
description = "Sample self-contained EagleOS .app bundle"
arch = "x86_64"
[entry]
binary = "${HELLOAPP_BIN}"
icon = "${STAGE_DIR}/helloapp-icon.txt"
[dependencies]
requires = []
EOF
    "${PKG_HOST}" build "${STAGE_DIR}/helloapp.toml" -o "${OUT_DIR}/helloapp-${DEMO_VER}.pkg"
    add_to_index "helloapp" "${DEMO_VER}" "app" "Sample self-contained EagleOS .app bundle" \
        "helloapp-${DEMO_VER}.pkg" "HelloApp.app" ""

    cat > "${STAGE_DIR}/hello-dep.toml" <<EOF
format = "eagleos-pkg-v1"
[package]
name = "hello-dep"
version = "${DEMO_VER}"
type = "cli"
description = "Dependency-resolution demo (requires helloapp)"
arch = "x86_64"
[entry]
binary = "${HELLOAPP_BIN}"
[dependencies]
requires = ["helloapp"]
EOF
    "${PKG_HOST}" build "${STAGE_DIR}/hello-dep.toml" -o "${OUT_DIR}/hello-dep-${DEMO_VER}.pkg"
    add_to_index "hello-dep" "${DEMO_VER}" "cli" "Dependency-resolution demo (requires helloapp)" \
        "hello-dep-${DEMO_VER}.pkg" "" '"helloapp"'
else
    echo "[warn] x86_64-eagleos-gcc not found; skipping helloapp build"
fi

# 2. Dynamic CLI ports (if present in diskfs/bin/)
pack_cli_bin "lua"  "5.4.7"  "Lua 5.4.7 scripting interpreter" "${REPO_ROOT}/diskfs/bin/lua"  ""
pack_cli_bin "kilo" "0.0.1"  "Kilo terminal text editor"       "${REPO_ROOT}/diskfs/bin/kilo" ""
pack_cli_bin "dash" "0.5.12" "Debian Almquist POSIX shell"     "${REPO_ROOT}/diskfs/bin/dash" ""

# 3. Synthetic 512-byte foreign .pkg fixtures (macOS XAR & FreeBSD Zstd)
python3 -c 'import sys; open(sys.argv[1],"wb").write(b"xar!\x00\x1c\x00\x01FAKE_MACOS_PKG_PAYLOAD".ljust(512, b"\x00"))' "${OUT_DIR}/foreign-macos.pkg"
python3 -c 'import sys; open(sys.argv[1],"wb").write(b"\x28\xb5\x2f\xfdFAKE_FREEBSD_ZSTD_PKG_PAYLOAD".ljust(512, b"\x00"))' "${OUT_DIR}/foreign-freebsd.pkg"

rm -rf "${STAGE_DIR}"
echo ""
echo "=== EagleOS HTTP Package Repository Ready: ${OUT_DIR} ==="
ls -lh "${OUT_DIR}"
echo ""
echo "Serve locally for QEMU (reachable at http://10.0.2.2:8000 inside EagleOS):"
echo "  python3 -m http.server 8000 --bind 127.0.0.1 --directory build/repo"
