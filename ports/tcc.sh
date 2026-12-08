#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/common.sh"

SRC="${CACHE_DIR}/tinycc"

echo "=== [Port] Dynamic Tiny C Compiler (tcc) + Native EagleOS C SDK ==="
if [ ! -d "${SRC}/.git" ]; then
    rm -rf "${SRC}"
    git clone --depth 1 --branch mob https://github.com/TinyCC/tinycc.git "${SRC}"
fi

cd "${SRC}"
git checkout -- include/tccdefs.h
make clean >/dev/null 2>&1 || true

./configure \
    --cpu=x86_64 \
    --cc="${CC}" \
    --ar="${AR}" \
    --extra-cflags="--sysroot=${SYSROOT} -O2 -fPIC" \
    --extra-ldflags="--sysroot=${SYSROOT} -Wl,-z,noexecstack" \
    --tccdir=/mnt/usr/lib/tcc \
    --sysincludepaths=/mnt/usr/lib/tcc/include:/mnt/usr/include \
    --libpaths='{B}:/mnt/usr/lib:/lib' \
    --crtprefix=/mnt/usr/lib \
    --elfinterp=/lib/ld.so \
    --config-bcheck=no \
    --config-backtrace=no

# Generate tccdefs_.h with host gcc, then inject x86-64 LP64 mlibc predefined macros
gcc -DC2STR conftest.c -o c2str.exe
./c2str.exe include/tccdefs.h tccdefs_.h

python3 - tccdefs_.h <<'PYEOF'
import re, sys

p = sys.argv[1]
txt = open(p, encoding="utf-8").read()

macros = [
    ("__eagleos__", "1"),
    ("__INT8_TYPE__", "signed char"),
    ("__INT16_TYPE__", "short"),
    ("__INT32_TYPE__", "int"),
    ("__INT64_TYPE__", "long"),
    ("__UINT8_TYPE__", "unsigned char"),
    ("__UINT16_TYPE__", "unsigned short"),
    ("__UINT32_TYPE__", "unsigned int"),
    ("__UINT64_TYPE__", "unsigned long"),
    ("__INT_LEAST8_TYPE__", "signed char"),
    ("__INT_LEAST16_TYPE__", "short"),
    ("__INT_LEAST32_TYPE__", "int"),
    ("__INT_LEAST64_TYPE__", "long"),
    ("__UINT_LEAST8_TYPE__", "unsigned char"),
    ("__UINT_LEAST16_TYPE__", "unsigned short"),
    ("__UINT_LEAST32_TYPE__", "unsigned int"),
    ("__UINT_LEAST64_TYPE__", "unsigned long"),
    ("__INT_FAST8_TYPE__", "signed char"),
    ("__INT_FAST16_TYPE__", "long"),
    ("__INT_FAST32_TYPE__", "long"),
    ("__INT_FAST64_TYPE__", "long"),
    ("__UINT_FAST8_TYPE__", "unsigned char"),
    ("__UINT_FAST16_TYPE__", "unsigned long"),
    ("__UINT_FAST32_TYPE__", "unsigned long"),
    ("__UINT_FAST64_TYPE__", "unsigned long"),
    ("__INTMAX_TYPE__", "long"),
    ("__UINTMAX_TYPE__", "unsigned long"),
    ("__INTPTR_TYPE__", "long"),
    ("__UINTPTR_TYPE__", "unsigned long"),
    ("__WINT_TYPE__", "unsigned int"),
    ("__CHAR16_TYPE__", "unsigned short"),
    ("__CHAR32_TYPE__", "unsigned int"),
    ("__INT8_C(c)", "c"),
    ("__INT16_C(c)", "c"),
    ("__INT32_C(c)", "c"),
    ("__INT64_C(c)", "c ## L"),
    ("__UINT8_C(c)", "c"),
    ("__UINT16_C(c)", "c"),
    ("__UINT32_C(c)", "c ## U"),
    ("__UINT64_C(c)", "c ## UL"),
    ("__INTMAX_C(c)", "c ## L"),
    ("__UINTMAX_C(c)", "c ## UL"),
    ("__SCHAR_MAX__", "127"),
    ("__SHRT_MAX__", "32767"),
    ("__INT_MAX__", "2147483647"),
    ("__LONG_MAX__", "9223372036854775807L"),
    ("__LONG_LONG_MAX__", "9223372036854775807LL"),
    ("__INT8_MAX__", "127"),
    ("__INT16_MAX__", "32767"),
    ("__INT32_MAX__", "2147483647"),
    ("__INT64_MAX__", "9223372036854775807L"),
    ("__UINT8_MAX__", "255"),
    ("__UINT16_MAX__", "65535"),
    ("__UINT32_MAX__", "4294967295U"),
    ("__UINT64_MAX__", "18446744073709551615UL"),
    ("__INTMAX_MAX__", "9223372036854775807L"),
    ("__UINTMAX_MAX__", "18446744073709551615UL"),
    ("__INTPTR_MAX__", "9223372036854775807L"),
    ("__UINTPTR_MAX__", "18446744073709551615UL"),
    ("__UINTPTR_WIDTH__", "64"),
    ("__PTRDIFF_MAX__", "9223372036854775807L"),
    ("__SIZE_MAX__", "18446744073709551615UL"),
    ("__WCHAR_MAX__", "2147483647"),
    ("__WCHAR_MIN__", "(-2147483647 - 1)"),
    ("__WINT_MAX__", "4294967295U"),
    ("__WINT_MIN__", "0U"),
    ("__SIG_ATOMIC_MAX__", "2147483647"),
    ("__SIG_ATOMIC_MIN__", "(-2147483647 - 1)"),
]

emit = []
for name, val in macros:
    base = name.split("(")[0]
    if not re.search(rf'"\s*#\s*define\s+{re.escape(base)}\b', txt):
        emit.append(f'    "#define {name} {val}\\n"')

block = "\n".join(emit) + "\n"
lines = txt.rstrip().splitlines()
if lines and lines[-1].strip().endswith(";"):
    out = "\n".join(lines[:-1]) + "\n" + block + lines[-1] + "\n"
else:
    out = "\n".join(lines) + "\n" + block

open(p, "w", encoding="utf-8", newline="\n").write(out)
print(f"[ok] Injected {len(emit)} mlibc macro strings into {p}")
PYEOF

grep -q '"#define __UINT8_TYPE__' tccdefs_.h || { echo "Error: __UINT8_TYPE__ missing from tccdefs_.h" >&2; exit 1; }

# Build only the target tcc executable
make -j"${JOBS}" tcc

port_install_bin "${SRC}/tcc" "${REPO_ROOT}/diskfs/bin/tcc"

# Cross-compile libtcc1.a with x86_64-eagleos-gcc
SDK_ROOT="${REPO_ROOT}/diskfs/usr"
rm -rf "${SDK_ROOT}"
mkdir -p "${SDK_ROOT}/include" "${SDK_ROOT}/lib/tcc/include"

LIBTCC1_BUILD="${CACHE_DIR}/libtcc1-build"
rm -rf "${LIBTCC1_BUILD}"
mkdir -p "${LIBTCC1_BUILD}"

LIBTCC1_OBJS=()
for f in lib/libtcc1.c lib/va_list.c lib/alloca.S lib/alloca86_64.S; do
    if [ -f "${SRC}/${f}" ]; then
        out_o="${LIBTCC1_BUILD}/$(basename "${f}").o"
        "${CC}" --sysroot="${SYSROOT}" -O2 -fPIC -c "${SRC}/${f}" -o "${out_o}"
        LIBTCC1_OBJS+=("${out_o}")
    fi
done
if [ "${#LIBTCC1_OBJS[@]}" -gt 0 ]; then
    "${AR}" rcs "${SDK_ROOT}/lib/tcc/libtcc1.a" "${LIBTCC1_OBJS[@]}"
    echo "[ok] Built libtcc1.a (${#LIBTCC1_OBJS[@]} objects) -> ${SDK_ROOT}/lib/tcc/libtcc1.a"
fi

# Stage tcc built-in headers + full mlibc sysroot headers into diskfs/usr/
cp -a "${SRC}/include/." "${SDK_ROOT}/lib/tcc/include/"
cp -a "${SYSROOT}/usr/include/." "${SDK_ROOT}/include/"

# Stage CRT startup objects (tcc expects crt1.o, crti.o, crtn.o in crtprefix)
cp -f "${SYSROOT}/usr/lib/crt0.o" "${SDK_ROOT}/lib/crt0.o"
cp -f "${SYSROOT}/usr/lib/crt0.o" "${SDK_ROOT}/lib/crt1.o"
cp -f "${SYSROOT}/usr/lib/Scrt0.o" "${SDK_ROOT}/lib/Scrt0.o"
cp -f "${SYSROOT}/usr/lib/crti.o" "${SDK_ROOT}/lib/crti.o"
cp -f "${SYSROOT}/usr/lib/crtn.o" "${SDK_ROOT}/lib/crtn.o"

# Stage stripped shared libraries so tcc resolves -lc/-lm/-lpthread/-ldl/-lrt at link time
for lib in libc.so libm.so libpthread.so libdl.so librt.so libeagleui.so; do
    if [ -f "${SYSROOT}/usr/lib/${lib}" ]; then
        cp -f "${SYSROOT}/usr/lib/${lib}" "${SDK_ROOT}/lib/${lib}"
        "${STRIP}" --strip-unneeded "${SDK_ROOT}/lib/${lib}"
    fi
done

echo "[ok] Staged native EagleOS C SDK -> ${SDK_ROOT}/ (headers + CRT + shared libs)"
