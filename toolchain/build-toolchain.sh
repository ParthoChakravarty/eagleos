#!/usr/bin/env bash
set -euo pipefail

# EagleOS v0.9.0-9.1A Cross-Toolchain Builder (Binutils + GCC + mlibc) for Fedora 45
# Target triple: x86_64-eagleos
# Usage:
#   ./toolchain/build-toolchain.sh            # Run all steps (1..5)
#   ./toolchain/build-toolchain.sh --from=3   # Resume from step 3

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

TARGET="x86_64-eagleos"
PREFIX="${SCRIPT_DIR}/prefix"
SYSROOT="${SCRIPT_DIR}/sysroot"
SRC_DIR="${SCRIPT_DIR}/src"
BUILD_DIR="${SCRIPT_DIR}/build"
JOBS="${JOBS:-$(nproc)}"

BINUTILS_VER="2.43.1"
GCC_VER="14.4.0"
MLIBC_TAG="5.0.0"

FROM_STEP=1
for arg in "$@"; do
    case "$arg" in
        --from=*) FROM_STEP="${arg#--from=}" ;;
        *) echo "Unknown option: $arg"; exit 1 ;;
    esac
done

TOOL_BIN="${PREFIX}/bin"
[ -x "${SCRIPT_DIR}/bin/${TARGET}-gcc" ] && TOOL_BIN="${SCRIPT_DIR}/bin"
export PATH="${TOOL_BIN}:${PREFIX}/bin:${PATH}"

mkdir -p "${PREFIX}" "${SYSROOT}/usr/include" "${SYSROOT}/usr/lib" "${SRC_DIR}" "${BUILD_DIR}"

check_deps() {
    local missing=()
    for cmd in gcc g++ make bison flex makeinfo curl tar xz python3 meson ninja git; do
        command -v "$cmd" >/dev/null 2>&1 || missing+=("$cmd")
    done
    if [ "${#missing[@]}" -gt 0 ]; then
        echo "Missing host tools: ${missing[*]}"
        echo "Install on Fedora 45 with:"
        echo "  sudo dnf install gcc gcc-c++ make bison flex texinfo gmp-devel mpfr-devel libmpc-devel meson ninja-build python3 git curl xz"
        exit 1
    fi
}

fetch_sources() {
    echo "=== [Step 1/5] Fetching Binutils ${BINUTILS_VER}, GCC ${GCC_VER}, and mlibc ${MLIBC_TAG} ==="
    cd "${SRC_DIR}"

    if [ ! -d "binutils-${BINUTILS_VER}" ]; then
        [ -f "binutils-${BINUTILS_VER}.tar.xz" ] || \
            curl -fLO "https://ftp.gnu.org/gnu/binutils/binutils-${BINUTILS_VER}.tar.xz"
        tar -xf "binutils-${BINUTILS_VER}.tar.xz"
    fi
    python3 "${SCRIPT_DIR}/scripts/patch_binutils.py" "${SRC_DIR}/binutils-${BINUTILS_VER}"

    if [ ! -d "gcc-${GCC_VER}" ]; then
        [ -f "gcc-${GCC_VER}.tar.xz" ] || \
            curl -fLO "https://ftp.gnu.org/gnu/gcc/gcc-${GCC_VER}/gcc-${GCC_VER}.tar.xz"
        tar -xf "gcc-${GCC_VER}.tar.xz"
    fi
    python3 "${SCRIPT_DIR}/scripts/patch_gcc.py" "${SRC_DIR}/gcc-${GCC_VER}"

    if [ ! -d "mlibc" ]; then
        git clone --depth 1 --branch "${MLIBC_TAG}" https://github.com/managarm/mlibc.git "${SRC_DIR}/mlibc"
    else
        git -C "${SRC_DIR}/mlibc" checkout -- meson.build >/dev/null 2>&1 || true
    fi
    python3 "${SCRIPT_DIR}/scripts/patch_mlibc.py" "${SRC_DIR}/mlibc" "${SCRIPT_DIR}/mlibc-sysdeps/eagleos"
}

write_meson_cross_file() {
    local tbin="${PREFIX}/bin"
    [ -x "${SCRIPT_DIR}/bin/${TARGET}-gcc" ] && tbin="${SCRIPT_DIR}/bin"
    cat > "${BUILD_DIR}/eagleos-cross.ini" <<EOF
[binaries]
c = '${tbin}/${TARGET}-gcc'
cpp = '${tbin}/${TARGET}-g++'
ar = '${tbin}/${TARGET}-ar'
strip = '${tbin}/${TARGET}-strip'

[built-in options]
c_args = ['--sysroot=${SYSROOT}']
cpp_args = ['--sysroot=${SYSROOT}', '-D_GNU_SOURCE']
c_link_args = ['--sysroot=${SYSROOT}', '-nostdlib']
cpp_link_args = ['--sysroot=${SYSROOT}', '-nostdlib']

[host_machine]
system = 'eagleos'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF
}

detect_mlibc_meson_opts() {
    python3 - "${SRC_DIR}/mlibc" <<'PYEOF'
import os, re, sys
src = sys.argv[1]
opt_text = ""
for fn in ("meson.options", "meson_options.txt"):
    p = os.path.join(src, fn)
    if os.path.isfile(p):
        opt_text = open(p, encoding="utf-8").read()
        break

opts = []
for name in ("linux", "crypt"):
    if re.search(rf"option\(\s*'disable_{name}_option'", opt_text):
        opts.append(f"-Ddisable_{name}_option=true")
    else:
        m = re.search(rf"option\(\s*'{name}_option'\s*,\s*type\s*:\s*'(\w+)'", opt_text)
        if m:
            opts.append(f"-D{name}_option=disabled" if m.group(1) == "feature" else f"-D{name}_option=false")

# Always disable host-libc tests / test suite during cross-build
for test_opt in ("build_tests", "build_tests_host_libc"):
    if re.search(rf"option\(\s*'{test_opt}'", opt_text):
        opts.append(f"-D{test_opt}=false")

print(" ".join(opts))
PYEOF
}

build_binutils() {
    echo "=== [Step 2/5] Building ${TARGET} Binutils ${BINUTILS_VER} ==="
    rm -rf "${BUILD_DIR}/binutils"
    mkdir -p "${BUILD_DIR}/binutils"
    cd "${BUILD_DIR}/binutils"

    "${SRC_DIR}/binutils-${BINUTILS_VER}/configure" \
        --target="${TARGET}" \
        --prefix="${PREFIX}" \
        --with-sysroot="${SYSROOT}" \
        --disable-nls \
        --disable-werror

    make -j"${JOBS}"
    make install
}

install_mlibc_headers() {
    echo "=== [Step 3/5] Installing mlibc headers into sysroot ==="
    python3 "${SCRIPT_DIR}/scripts/patch_mlibc.py" "${SRC_DIR}/mlibc" "${SCRIPT_DIR}/mlibc-sysdeps/eagleos"
    write_meson_cross_file
    rm -rf "${BUILD_DIR}/mlibc-headers"
    local extra_opts
    extra_opts="$(detect_mlibc_meson_opts)"
    # shellcheck disable=SC2086
    meson setup "${BUILD_DIR}/mlibc-headers" "${SRC_DIR}/mlibc" \
        --cross-file="${BUILD_DIR}/eagleos-cross.ini" \
        --prefix=/usr \
        --libdir=lib \
        -Dheaders_only=true \
        ${extra_opts}
    DESTDIR="${SYSROOT}" ninja -C "${BUILD_DIR}/mlibc-headers" install
}

build_gcc() {
    echo "=== [Step 4/5] Building ${TARGET} GCC ${GCC_VER} (C + C++ + libgcc) ==="
    rm -rf "${BUILD_DIR}/gcc"
    mkdir -p "${BUILD_DIR}/gcc"
    cd "${BUILD_DIR}/gcc"

    # Keep __cplusplus intact for libcody's C++11 probe while disabling C++20 char8_t
    # on newer host compilers (e.g. Fedora 45 GCC 16).
    CFLAGS="-O2" \
    CXXFLAGS="-O2 -fno-char8_t" \
    CXXFLAGS_FOR_BUILD="-O2 -fno-char8_t" \
    "${SRC_DIR}/gcc-${GCC_VER}/configure" \
        --target="${TARGET}" \
        --prefix="${PREFIX}" \
        --with-sysroot="${SYSROOT}" \
        --enable-languages=c,c++ \
        --disable-nls \
        --disable-shared \
        --disable-multilib

    make -j"${JOBS}" \
        CXXFLAGS="-O2 -fno-char8_t" \
        CXXFLAGS_FOR_BUILD="-O2 -fno-char8_t" \
        all-gcc all-target-libgcc
    make install-gcc install-target-libgcc
}

build_mlibc_and_verify() {
    echo "=== [Step 5/5] Building static mlibc + compiling mlibc_hello verification app ==="
    python3 "${SCRIPT_DIR}/scripts/patch_mlibc.py" "${SRC_DIR}/mlibc" "${SCRIPT_DIR}/mlibc-sysdeps/eagleos"
    write_meson_cross_file
    rm -rf "${BUILD_DIR}/mlibc"
    local extra_opts
    extra_opts="$(detect_mlibc_meson_opts)"
    # shellcheck disable=SC2086
    meson setup "${BUILD_DIR}/mlibc" "${SRC_DIR}/mlibc" \
        --cross-file="${BUILD_DIR}/eagleos-cross.ini" \
        --prefix=/usr \
        --libdir=lib \
        -Ddefault_library=static \
        ${extra_opts}
    DESTDIR="${SYSROOT}" ninja -C "${BUILD_DIR}/mlibc" install

    echo "Compiling userland/examples/mlibc_hello.c with ${TARGET}-gcc..."
    mkdir -p "${REPO_ROOT}/initramfs/bin"
    "${TOOL_BIN}/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -static \
        "${REPO_ROOT}/userland/examples/mlibc_hello.c" \
        -o "${REPO_ROOT}/initramfs/bin/mlibc_hello"
    "${TOOL_BIN}/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/mlibc_hello"

    echo ""
    echo "SUCCESS! x86_64-eagleos toolchain and mlibc are ready:"
    echo "  Compiler: ${PREFIX}/bin/${TARGET}-gcc"
    echo "  Sysroot:  ${SYSROOT}"
    echo "  Test app: ${REPO_ROOT}/initramfs/bin/mlibc_hello"
    echo ""
    echo "Rebuild EagleOS and test mlibc_hello inside QEMU:"
    echo "  make clean && make && make check && make run"
    echo "  eagle:/$ mlibc_hello"
}

check_deps
[ "${FROM_STEP}" -le 1 ] && fetch_sources
[ "${FROM_STEP}" -le 2 ] && build_binutils
[ "${FROM_STEP}" -le 3 ] && install_mlibc_headers
[ "${FROM_STEP}" -le 4 ] && build_gcc
[ "${FROM_STEP}" -le 5 ] && build_mlibc_and_verify
