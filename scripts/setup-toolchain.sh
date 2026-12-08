#!/usr/bin/env bash
set -euo pipefail

# One-time setup after extracting a new EagleOS release zip.
# Links your existing x86_64-eagleos cross-compiler without duplicating ~1.5+ GB,
# copies sysroot/build caches, and creates sysroot-pinned wrappers in toolchain/bin/
# so GCC never silently links against an older version's sysroot.
#
# Usage:
#   ./scripts/setup-toolchain.sh /path/to/old/eagleos
# Example:
#   ./scripts/setup-toolchain.sh ../EagleOS-v0.8.1-source/eagleos

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NEW_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
TARGET="x86_64-eagleos"

if [ $# -lt 1 ]; then
    echo "Usage: $0 <path-to-previous-eagleos-dir>" >&2
    echo "Example: $0 ../EagleOS-v0.8.1-source/eagleos" >&2
    exit 1
fi

OLD_ROOT="$(cd "$1" && pwd)"
if [ ! -x "${OLD_ROOT}/toolchain/prefix/bin/${TARGET}-gcc" ]; then
    echo "Error: ${OLD_ROOT}/toolchain/prefix/bin/${TARGET}-gcc not found." >&2
    exit 1
fi

NEW_TC="${NEW_ROOT}/toolchain"
OLD_TC="${OLD_ROOT}/toolchain"
NEW_SYSROOT="${NEW_TC}/sysroot"

mkdir -p "${NEW_TC}"

# 1. Symlink toolchain/prefix to the real underlying prefix (avoids dangling symlink chains)
REAL_PREFIX="$(readlink -f "${OLD_TC}/prefix")"
if [ -L "${NEW_TC}/prefix" ] || [ ! -e "${NEW_TC}/prefix" ]; then
    ln -sfn "${REAL_PREFIX}" "${NEW_TC}/prefix"
    echo "[ok] Linked toolchain/prefix -> ${REAL_PREFIX}"
else
    echo "[skip] toolchain/prefix is already a real directory"
fi

# 2. Copy sysroot and build cache (never touch toolchain/mlibc-sysdeps or toolchain/src/mlibc)
if [ -d "${OLD_TC}/sysroot" ] && [ ! -d "${NEW_SYSROOT}" ]; then
    cp -a "${OLD_TC}/sysroot" "${NEW_SYSROOT}"
    echo "[ok] Copied toolchain/sysroot"
else
    mkdir -p "${NEW_SYSROOT}/usr/include" "${NEW_SYSROOT}/usr/lib"
    echo "[ok] Keeping existing toolchain/sysroot"
fi

if [ -d "${OLD_TC}/build" ] && [ ! -d "${NEW_TC}/build" ]; then
    cp -a "${OLD_TC}/build" "${NEW_TC}/build"
    echo "[ok] Copied toolchain/build"
fi

# 3. Create sysroot-pinned wrappers in toolchain/bin/ so every build uses THIS tree's sysroot
BIN_DIR="${NEW_TC}/bin"
rm -rf "${BIN_DIR}"
mkdir -p "${BIN_DIR}"

for tool_path in "${REAL_PREFIX}/bin/${TARGET}-"*; do
    [ -e "${tool_path}" ] || continue
    tool_name="$(basename "${tool_path}")"
    case "${tool_name}" in
        "${TARGET}-gcc"|"${TARGET}-g++"|"${TARGET}-cc"|"${TARGET}-c++")
            cat > "${BIN_DIR}/${tool_name}" <<EOF
#!/usr/bin/env bash
exec "${tool_path}" --sysroot="${NEW_SYSROOT}" "\$@"
EOF
            chmod 0755 "${BIN_DIR}/${tool_name}"
            ;;
        *)
            ln -sfn "${tool_path}" "${BIN_DIR}/${tool_name}"
            ;;
    esac
done

echo "[ok] Created sysroot-pinned wrappers in toolchain/bin/"
echo "     Active sysroot: $("${BIN_DIR}/${TARGET}-gcc" -print-sysroot)"
echo ""
echo "Next steps:"
echo "  ./toolchain/build-toolchain.sh --from=5"
echo "  make disk && make && make check && make run"
