#!/usr/bin/env bash
set -euo pipefail

# EagleOS v0.9.0 Relocatable Cross-Toolchain Builder (Binutils + GCC + static & shared mlibc)
# Target triple: x86_64-eagleos
#
# Usage:
#   ./toolchain/build-toolchain.sh            # Run all steps (1..5)
#   ./toolchain/build-toolchain.sh --from=5   # Rebuild mlibc (static + shared) & verification apps

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

TARGET="x86_64-eagleos"
PREFIX="${SCRIPT_DIR}/prefix"
# Placing SYSROOT inside PREFIX enables GCC's built-in relative sysroot relocation:
# moving or copying toolchain/prefix anywhere automatically updates -print-sysroot.
SYSROOT="${PREFIX}/sysroot"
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

export PATH="${PREFIX}/bin:${PATH}"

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
    echo "=== [Step 1/5] Fetching & patching Binutils ${BINUTILS_VER}, GCC ${GCC_VER}, and mlibc ${MLIBC_TAG} ==="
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
    cat > "${BUILD_DIR}/eagleos-cross.ini" <<EOF
[binaries]
c = '${PREFIX}/bin/${TARGET}-gcc'
cpp = '${PREFIX}/bin/${TARGET}-g++'
ar = '${PREFIX}/bin/${TARGET}-ar'
strip = '${PREFIX}/bin/${TARGET}-strip'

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

for test_opt in ("build_tests", "build_tests_host_libc"):
    if re.search(rf"option\(\s*'{test_opt}'", opt_text):
        opts.append(f"-D{test_opt}=false")

if re.search(r"option\(\s*'default_library_paths'", opt_text):
    opts.append('-Ddefault_library_paths=["/lib","/usr/lib","/mnt/lib"]')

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
    echo "=== [Step 4/5] Building ${TARGET} GCC ${GCC_VER} (C + C++ + PIC libgcc + crtbeginS/T) ==="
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
        --enable-initfini-array \
        --enable-threads=posix \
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
    echo "=== [Step 5/5] Building static + shared mlibc (ld.so + libc.so) & verification apps ==="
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
        -Ddefault_library=both \
        ${extra_opts}
    DESTDIR="${SYSROOT}" ninja -C "${BUILD_DIR}/mlibc" install

    # Stage runtime linker, libc.so, and all mlibc stub shared libraries into initramfs/lib/
    mkdir -p "${REPO_ROOT}/initramfs/lib" "${REPO_ROOT}/initramfs/bin" "${REPO_ROOT}/diskfs/bin"
    for lib in ld.so libc.so libpthread.so libm.so libdl.so librt.so libutil.so libresolv.so libssp.so; do
        if [ -f "${SYSROOT}/usr/lib/${lib}" ]; then
            cp -f "${SYSROOT}/usr/lib/${lib}" "${REPO_ROOT}/initramfs/lib/${lib}"
            "${PREFIX}/bin/${TARGET}-strip" --strip-unneeded "${REPO_ROOT}/initramfs/lib/${lib}"
        fi
    done

    echo "Compiling static userland/examples/mlibc_hello.c -> initramfs/bin/mlibc_hello..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -static -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/mlibc_hello.c" \
        -o "${REPO_ROOT}/initramfs/bin/mlibc_hello"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/mlibc_hello"

    echo "Compiling shared libdemo.so + dynamic PIE mlibc_dyn (\$ORIGIN RPATH) -> diskfs/bin/..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIC -shared -Wl,-z,noexecstack \
        -Wl,-soname,libdemo.so \
        "${REPO_ROOT}/userland/examples/libdemo.c" \
        -o "${REPO_ROOT}/diskfs/bin/libdemo.so"
    "${PREFIX}/bin/${TARGET}-strip" --strip-unneeded "${REPO_ROOT}/diskfs/bin/libdemo.so"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/mlibc_dyn.c" \
        -L"${REPO_ROOT}/diskfs/bin" -ldemo \
        -Wl,-rpath,'$ORIGIN' \
        -o "${REPO_ROOT}/diskfs/bin/mlibc_dyn"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/mlibc_dyn"

    echo "Compiling runtime plugin diskfs/lib/libdlplug.so & /mnt/bin/dltest (dlopen/dlsym)..."
    mkdir -p "${REPO_ROOT}/diskfs/lib"
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -Werror -fPIC -shared -Wl,-z,noexecstack \
        -Wl,-soname,libdlplug.so \
        "${REPO_ROOT}/userland/examples/dlplug.c" \
        -o "${REPO_ROOT}/diskfs/lib/libdlplug.so"
    "${PREFIX}/bin/${TARGET}-strip" --strip-unneeded "${REPO_ROOT}/diskfs/lib/libdlplug.so"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -Werror -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/dltest.c" -ldl \
        -o "${REPO_ROOT}/diskfs/bin/dltest"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/dltest"

    echo "Compiling dynamic pthread_test & ipc_test -> diskfs/bin/..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/pthread_test.c" -lpthread \
        -o "${REPO_ROOT}/diskfs/bin/pthread_test"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/pthread_test"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/ipc_test.c" \
        -o "${REPO_ROOT}/diskfs/bin/ipc_test"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/ipc_test"

    echo "Compiling dynamic /bin/eagled & /bin/eaglectl -> initramfs/bin/..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/eagled/eagled.c" \
        -o "${REPO_ROOT}/initramfs/bin/eagled"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/eagled"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/eagled/eaglectl.c" \
        -o "${REPO_ROOT}/initramfs/bin/eaglectl"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/eaglectl"

    echo "Compiling dynamic /bin/dhcpc, /bin/nslookup, & /mnt/bin/udp_test..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        -I"${REPO_ROOT}/include" \
        "${REPO_ROOT}/userland/net/dhcpc.c" \
        -o "${REPO_ROOT}/initramfs/bin/dhcpc"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/dhcpc"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/net/nslookup.c" \
        -o "${REPO_ROOT}/initramfs/bin/nslookup"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/nslookup"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/udp_test.c" \
        -o "${REPO_ROOT}/diskfs/bin/udp_test"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/udp_test"

    echo "Compiling dynamic /bin/ntpdate (SNTPv4 clock sync) -> initramfs/bin/ntpdate..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -Werror -fPIE -pie -Wl,-z,noexecstack \
        -I"${REPO_ROOT}/include" \
        "${REPO_ROOT}/userland/net/ntpdate.c" \
        -o "${REPO_ROOT}/initramfs/bin/ntpdate"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/ntpdate"

    TLS_CFLAGS=()
    TLS_LIBS=()
    if [ -f "${SYSROOT}/usr/lib/libmbedtls.a" ] && [ -f "${SYSROOT}/usr/include/mbedtls/ssl.h" ]; then
        TLS_CFLAGS=(-DEAGLEOS_HAVE_MBEDTLS)
        TLS_LIBS=(-lmbedtls -lmbedx509 -lmbedcrypto)
        echo "Detected mbedTLS in sysroot — enabling HTTPS/TLS 1.2+1.3 in /bin/fetch and /bin/pkg!"
    fi

    echo "Compiling dynamic /bin/fetch & /mnt/bin/tcp_test..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra "${TLS_CFLAGS[@]}" -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/net/fetch.c" "${TLS_LIBS[@]}" \
        -o "${REPO_ROOT}/initramfs/bin/fetch"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/fetch"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/tcp_test.c" \
        -o "${REPO_ROOT}/diskfs/bin/tcp_test"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/tcp_test"

    echo "Compiling dynamic /bin/pkg -> initramfs/bin/pkg..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra "${TLS_CFLAGS[@]}" -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/pkg/pkg.c" "${TLS_LIBS[@]}" \
        -o "${REPO_ROOT}/initramfs/bin/pkg"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/pkg"

    echo "Compiling dynamic /bin/play (WAV & synth audio player) -> initramfs/bin/play..."
    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -Werror -fPIE -pie -Wl,-z,noexecstack \
        -I"${REPO_ROOT}/include" \
        "${REPO_ROOT}/userland/audio/play.c" -lm \
        -o "${REPO_ROOT}/initramfs/bin/play"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/play"

    echo "Installing EagleOS public GUI/IPC headers into sysroot & building /lib/libeagleui.so..."
    mkdir -p "${SYSROOT}/usr/include/eagleos" "${SYSROOT}/usr/lib" "${REPO_ROOT}/initramfs/lib"
    cp -f "${REPO_ROOT}/include/eagleos/syscall.h" "${SYSROOT}/usr/include/eagleos/syscall.h"
    cp -f "${REPO_ROOT}/include/eagleos/wm.h"      "${SYSROOT}/usr/include/eagleos/wm.h"
    cp -f "${REPO_ROOT}/include/eagleos/ui.h"      "${SYSROOT}/usr/include/eagleos/ui.h"

    "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -Werror -fPIC -shared \
        -Wl,-z,noexecstack -Wl,-soname,libeagleui.so \
        -I"${REPO_ROOT}/include" \
        "${REPO_ROOT}/userland/libeagleui/ttf.c" \
        "${REPO_ROOT}/userland/libeagleui/eagleui.c" \
        -lm \
        -o "${SYSROOT}/usr/lib/libeagleui.so"
    cp -f "${SYSROOT}/usr/lib/libeagleui.so" "${REPO_ROOT}/initramfs/lib/libeagleui.so"
    "${PREFIX}/bin/${TARGET}-strip" --strip-unneeded "${REPO_ROOT}/initramfs/lib/libeagleui.so"

    echo "Compiling EagleOS v0.22.0 compositor & native desktop apps against -leagleui..."
    for wm_app in eagledm terminal files notes settings sysmon guihello fontview; do
        "${PREFIX}/bin/${TARGET}-gcc" --sysroot="${SYSROOT}" -O2 -Wall -Wextra -Werror -fPIE -pie -Wl,-z,noexecstack \
            -I"${REPO_ROOT}/include" \
            "${REPO_ROOT}/userland/wm/${wm_app}.c" \
            -leagleui \
            -o "${REPO_ROOT}/initramfs/bin/${wm_app}"
        "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/initramfs/bin/${wm_app}"
    done

    echo "Staging native .app bundles (Terminal, Files, SysMon, FontView) into initramfs/Applications & diskfs/Applications..."
    stage_app_bundle() {
        local app_dir="$1" name="$2" bundle="$3" bin="$4" desc="$5"
        mkdir -p "${app_dir}/${bundle}"
        cp -f "${REPO_ROOT}/initramfs/bin/${bin}" "${app_dir}/${bundle}/${bin}"
        chmod 0755 "${app_dir}/${bundle}/${bin}"
        cat > "${app_dir}/${bundle}/PKGINFO" <<EOF
format = "eagleos-pkg-v1"
[package]
name = "${name}"
version = "0.22.0"
type = "app"
bundle = "${bundle}"
description = "${desc}"
arch = "x86_64"
[entry]
binary = "${bin}"
[dependencies]
requires = []
EOF
    }
    for target_apps in "${REPO_ROOT}/initramfs/Applications" "${REPO_ROOT}/diskfs/Applications"; do
        stage_app_bundle "${target_apps}" "terminal" "Terminal.app" "terminal" "EagleOS native GUI Terminal emulator"
        stage_app_bundle "${target_apps}" "files"    "Files.app"    "files"    "EagleOS native GUI File Manager"
        stage_app_bundle "${target_apps}" "notes"    "Notes.app"    "notes"    "EagleOS native GUI Text & C Editor"
        stage_app_bundle "${target_apps}" "settings" "Settings.app" "settings" "EagleOS System Preferences"
        stage_app_bundle "${target_apps}" "sysmon"   "SysMon.app"   "sysmon"   "EagleOS System Telemetry Monitor"
        stage_app_bundle "${target_apps}" "fontview" "FontView.app" "fontview" "EagleOS TrueType & Widget Showcase"
    done


    echo "Staging native libeagleui GUI SDK (headers + libeagleui.so) into diskfs/usr/..."
    mkdir -p "${REPO_ROOT}/diskfs/usr/include/eagleos" "${REPO_ROOT}/diskfs/usr/lib"
    cp -f "${REPO_ROOT}/include/eagleos/syscall.h" "${REPO_ROOT}/diskfs/usr/include/eagleos/syscall.h"
    cp -f "${REPO_ROOT}/include/eagleos/wm.h"      "${REPO_ROOT}/diskfs/usr/include/eagleos/wm.h"
    cp -f "${REPO_ROOT}/include/eagleos/ui.h"      "${REPO_ROOT}/diskfs/usr/include/eagleos/ui.h"
    cp -f "${REPO_ROOT}/initramfs/lib/libeagleui.so" "${REPO_ROOT}/diskfs/usr/lib/libeagleui.so"

    echo ""
    echo "SUCCESS! Relocatable x86_64-eagleos toolchain (static + dynamic ld.so) is ready:"
    echo "  Compiler:     ${PREFIX}/bin/${TARGET}-gcc"
    echo "  Sysroot:      $("${PREFIX}/bin/${TARGET}-gcc" -print-sysroot)"
    echo "  Runtime libs: initramfs/lib/ld.so, initramfs/lib/libc.so"
    echo "  Static test:  initramfs/bin/mlibc_hello"
    echo "  Dynamic test: diskfs/bin/mlibc_dyn + diskfs/bin/libdemo.so (\$ORIGIN RPATH)"
    echo ""
    echo "Rebuild EagleOS and test both static and dynamic binaries inside QEMU:"
    echo "  make disk && make && make check && make run"
    echo "  eagle:/$ mlibc_hello"
    echo "  eagle:/$ mlibc_dyn"
}

build_libstdcxx() {
    echo "=== [Step 6/6] Building C++17/20 libstdc++ (GCC ${GCC_VER}) & /mnt/bin/cxxtest ==="
    if [ ! -x "${PREFIX}/bin/${TARGET}-g++" ]; then
        echo "Error: ${PREFIX}/bin/${TARGET}-g++ not found. Build or link the toolchain first." >&2
        exit 1
    fi

    mkdir -p "${SRC_DIR}" "${BUILD_DIR}"
    cd "${SRC_DIR}"
    if [ ! -d "gcc-${GCC_VER}" ]; then
        if [ ! -f "gcc-${GCC_VER}.tar.xz" ]; then
            echo "[fetch] Downloading gcc-${GCC_VER}.tar.xz for libstdc++-v3..."
            curl -fLO "https://ftp.gnu.org/gnu/gcc/gcc-${GCC_VER}/gcc-${GCC_VER}.tar.xz"
        fi
        tar -xf "gcc-${GCC_VER}.tar.xz"
    fi
    python3 "${SCRIPT_DIR}/scripts/patch_gcc.py" "${SRC_DIR}/gcc-${GCC_VER}"

    local GXX_INC="${PREFIX}/${TARGET}/include/c++/${GCC_VER}"
    local BUILD_HOST
    BUILD_HOST="$(gcc -dumpmachine)"

    mkdir -p "${BUILD_DIR}/libgcc"
    ln -sf "${SRC_DIR}/gcc-${GCC_VER}/libgcc/gthr-posix.h" "${BUILD_DIR}/libgcc/gthr-default.h"
    rm -rf "${BUILD_DIR}/libstdcxx"
    mkdir -p "${BUILD_DIR}/libstdcxx"
    cd "${BUILD_DIR}/libstdcxx"

    CC="${PREFIX}/bin/${TARGET}-gcc --sysroot=${SYSROOT}" \
    CXX="${PREFIX}/bin/${TARGET}-g++ --sysroot=${SYSROOT}" \
    CPP="${PREFIX}/bin/${TARGET}-gcc --sysroot=${SYSROOT} -E" \
    AR="${PREFIX}/bin/${TARGET}-ar" \
    RANLIB="${PREFIX}/bin/${TARGET}-ranlib" \
    CFLAGS="-O2 -fPIC" \
    CXXFLAGS="-O2 -fPIC" \
    "${SRC_DIR}/gcc-${GCC_VER}/libstdc++-v3/configure" \
        --host="${TARGET}" \
        --build="${BUILD_HOST}" \
        --prefix="${PREFIX}" \
        --with-sysroot="${SYSROOT}" \
        --with-gxx-include-dir="${GXX_INC}" \
        --disable-shared \
        --with-pic \
        --disable-nls \
        --disable-multilib \
        --disable-libstdcxx-pch \
        --disable-libstdcxx-verbose \
        --enable-threads=posix \
        --with-newlib=no

    make -j"${JOBS}"
    make install

    for alib in libstdc++.a libsupc++.a libstdc++exp.a libstdc++fs.a; do
        if [ -f "${PREFIX}/${TARGET}/lib/${alib}" ]; then
            cp -f "${PREFIX}/${TARGET}/lib/${alib}" "${SYSROOT}/usr/lib/${alib}"
        elif [ -f "${PREFIX}/lib/${alib}" ]; then
            mkdir -p "${PREFIX}/${TARGET}/lib"
            cp -f "${PREFIX}/lib/${alib}" "${PREFIX}/${TARGET}/lib/${alib}"
            cp -f "${PREFIX}/lib/${alib}" "${SYSROOT}/usr/lib/${alib}"
        fi
    done

    echo "Compiling C++20 verification app userland/examples/cxxtest.cpp -> diskfs/bin/cxxtest..."
    mkdir -p "${REPO_ROOT}/diskfs/bin"
    "${PREFIX}/bin/${TARGET}-g++" --sysroot="${SYSROOT}" -std=c++20 -O2 -Wall -Wextra -Werror \
        -fPIE -pie -Wl,-z,noexecstack \
        "${REPO_ROOT}/userland/examples/cxxtest.cpp" -lpthread \
        -o "${REPO_ROOT}/diskfs/bin/cxxtest"
    "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/cxxtest"
    echo "[ok] C++17/20 libstdc++ installed and /mnt/bin/cxxtest ready!"
}

check_deps
[ "${FROM_STEP}" -le 1 ] && fetch_sources
[ "${FROM_STEP}" -le 2 ] && build_binutils
[ "${FROM_STEP}" -le 3 ] && install_mlibc_headers
[ "${FROM_STEP}" -le 4 ] && build_gcc
[ "${FROM_STEP}" -le 5 ] && build_mlibc_and_verify
[ "${FROM_STEP}" -le 6 ] && {
    if [ "${FROM_STEP}" -eq 6 ]; then
        build_libstdcxx
    elif [ -f "${PREFIX}/${TARGET}/lib/libstdc++.a" ] || [ -f "${SYSROOT}/usr/lib/libstdc++.a" ]; then
        if [ -f "${REPO_ROOT}/userland/examples/cxxtest.cpp" ]; then
            echo "Detected existing libstdc++.a — compiling /mnt/bin/cxxtest..."
            "${PREFIX}/bin/${TARGET}-g++" --sysroot="${SYSROOT}" -std=c++20 -O2 -Wall -Wextra -Werror \
                -fPIE -pie -Wl,-z,noexecstack \
                "${REPO_ROOT}/userland/examples/cxxtest.cpp" -lpthread \
                -o "${REPO_ROOT}/diskfs/bin/cxxtest"
            "${PREFIX}/bin/${TARGET}-strip" --strip-all "${REPO_ROOT}/diskfs/bin/cxxtest"
        fi
    fi
}
