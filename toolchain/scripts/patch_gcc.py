#!/usr/bin/env python3
"""Idempotently patch GNU GCC (14.x-15.x) for target x86_64-eagleos (C, C++, PIC libgcc, libstdc++-v3)."""
import os
import re
import sys

def insert_regex_once(path, pattern, snippet, after=False, marker='eagleos'):
    with open(path, 'r', encoding='utf-8') as f:
        data = f.read()
    if marker in data:
        print(f"  [skip] {path} already patched ({marker})")
        return
    m = re.search(pattern, data, re.MULTILINE)
    if not m:
        raise RuntimeError(f"Pattern not found in {path}: {pattern!r}")
    pos = m.end() if after else m.start()
    data = data[:pos] + snippet + data[pos:]
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(data)
    print(f"  [ok]   {path}")

def main():
    if len(sys.argv) != 2:
        sys.exit("Usage: patch_gcc.py <gcc-src-dir>")
    src = sys.argv[1]

    insert_regex_once(
        os.path.join(src, 'config.sub'),
        r'haiku\*\s*\|',
        ' eagleos* |',
        after=True
    )

    cfg_h = os.path.join(src, 'gcc/config/eagleos.h')
    with open(cfg_h, 'w', encoding='utf-8', newline='\n') as f:
        f.write(
            '#undef TARGET_EAGLEOS\n'
            '#define TARGET_EAGLEOS 1\n\n'
            '#undef LIB_SPEC\n'
            '#define LIB_SPEC "%{pthread:-lpthread} -lc"\n\n'
            '#undef STARTFILE_SPEC\n'
            '#define STARTFILE_SPEC "%{!shared: %{pie:Scrt0.o%s;:crt0.o%s}} crti.o%s %{static:crtbeginT.o%s;shared|pie:crtbeginS.o%s;:crtbegin.o%s}"\n\n'
            '#undef ENDFILE_SPEC\n'
            '#define ENDFILE_SPEC "%{shared|pie:crtendS.o%s;:crtend.o%s} crtn.o%s"\n\n'
            '#undef LINK_SPEC\n'
            '#define LINK_SPEC "-z max-page-size=0x1000 %{shared:-shared} %{static:-static} %{!shared: %{!static: %{rdynamic:-export-dynamic} -dynamic-linker /lib/ld.so}}"\n\n'
            '#undef TARGET_OS_CPP_BUILTINS\n'
            '#define TARGET_OS_CPP_BUILTINS()         \\\n'
            '  do {                                   \\\n'
            '    builtin_define ("__eagleos__");      \\\n'
            '    builtin_define ("__unix__");         \\\n'
            '    builtin_assert ("system=eagleos");   \\\n'
            '    builtin_assert ("system=unix");      \\\n'
            '    builtin_assert ("system=posix");     \\\n'
            '  } while (0)\n'
        )
    print(f"  [ok]   {cfg_h}")

    cfg_gcc = os.path.join(src, 'gcc/config.gcc')
    with open(cfg_gcc, 'r', encoding='utf-8') as f:
        data = f.read()
    if 'eagleos' not in data:
        m1 = re.search(r'^[ \t]*\*-\*-fuchsia\*[^\n]*\)', data, re.MULTILINE)
        if not m1:
            raise RuntimeError("Generic OS anchor not found in gcc/config.gcc")
        s1 = (
            '*-*-eagleos*)\n'
            '  gas=yes\n'
            '  gnu_ld=yes\n'
            '  default_use_cxa_atexit=yes\n'
            '  use_gcc_stdint=provide\n'
            '  extra_options="${extra_options} gnu-user.opt"\n'
            '  case ${enable_threads} in\n'
            '    "" | yes | posix) thread_file=\'posix\' ;;\n'
            '  esac\n'
            '  ;;\n'
        )
        data = data[:m1.start()] + s1 + data[m1.start():]

        m2 = re.search(r'^[ \t]*x86_64-\*-elf\*[^\n]*\)', data, re.MULTILINE)
        if not m2:
            raise RuntimeError("x86_64-*-elf* anchor not found in gcc/config.gcc")
        s2 = (
            'x86_64-*-eagleos*)\n'
            '\ttm_file="${tm_file} i386/unix.h i386/att.h elfos.h glibc-stdint.h i386/i386elf.h i386/x86-64.h eagleos.h"\n'
            '\t;;\n'
        )
        data = data[:m2.start()] + s2 + data[m2.start():]

        with open(cfg_gcc, 'w', encoding='utf-8', newline='\n') as f:
            f.write(data)
        print(f"  [ok]   {cfg_gcc}")
    else:
        print(f"  [skip] {cfg_gcc} already patched")

    libgcc_host = os.path.join(src, 'libgcc/config.host')
    with open(libgcc_host, 'r', encoding='utf-8') as f:
        lg = f.read()
    old_parts = 'extra_parts="$extra_parts crtbegin.o crtend.o"'
    new_parts = 'extra_parts="$extra_parts crtbegin.o crtend.o crtbeginS.o crtendS.o crtbeginT.o"'
    if 'x86_64-*-eagleos*)' in lg:
        if 'crtbeginS.o' not in lg:
            lg = lg.replace(old_parts, new_parts, 1)
            with open(libgcc_host, 'w', encoding='utf-8', newline='\n') as f:
                f.write(lg)
            print(f"  [ok]   Upgraded {libgcc_host} with crtbeginS/crtendS/crtbeginT")
        else:
            print(f"  [skip] {libgcc_host} already patched")
    else:
        libgcc_snippet = (
            'x86_64-*-eagleos*)\n'
            f'\t{new_parts}\n'
            '\ttmake_file="$tmake_file i386/t-crtstuff t-crtstuff-pic t-libgcc-pic"\n'
            '\t;;\n'
        )
        insert_regex_once(
            libgcc_host,
            r'^[ \t]*x86_64-\*-elf\*[^\n]*\)',
            libgcc_snippet,
            after=False
        )

    insert_regex_once(
        os.path.join(src, 'fixincludes/mkfixinc.sh'),
        r'case \$machine in\n',
        '    *-*-eagleos* | \\\n',
        after=True
    )

    # Patch libstdc++-v3/crossconfig.m4 and generated libstdc++-v3/configure for *-eagleos*
    # (Avoids requiring exact GNU autoconf 2.69 on modern Fedora hosts!)
    libstdcxx_cfg = os.path.join(src, 'libstdc++-v3/configure')
    if os.path.isfile(libstdcxx_cfg):
        with open(libstdcxx_cfg, 'r', encoding='utf-8') as f:
            lsc = f.read()
        changed = False
        if '*-eagleos*)' not in lsc:
            # Add *-eagleos* cross-config branch right before *-fuchsia*)
            m = re.search(r'^[ \t]*\*-\*-fuchsia\*\)', lsc, re.MULTILINE)
            if not m:
                m = re.search(r'^[ \t]*\*-freebsd\*\)', lsc, re.MULTILINE)
            if not m:
                raise RuntimeError("Cross-config host anchor not found in libstdc++-v3/configure")
            eagle_cross = (
                '  *-eagleos*)\n'
                '    $as_echo "#define HAVE_ACOSF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_ASINF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_ATAN2F 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_ATANF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_CEILF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_COSF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_COSHF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_EXPF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_FABSF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_FLOORF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_FMODF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_FREXPF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_HYPOT 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_HYPOTF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_LDEXPF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_LOG10F 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_LOGF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_MODFF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_POWF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_SINF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_SINHF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_SQRTF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_TANF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_TANHF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_STRTOF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_STRTOLD 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_ISNAN 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_ISINF 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_FINITE 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_ISATTY 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_POLL 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_SYS_IOCTL_H 1" >>confdefs.h\n'
                '    $as_echo "#define HAVE_TLS 1" >>confdefs.h\n'
                '    $as_echo "#define _GLIBCXX_USE_CLOCK_MONOTONIC 1" >>confdefs.h\n'
                '    $as_echo "#define _GLIBCXX_USE_CLOCK_REALTIME 1" >>confdefs.h\n'
                '    $as_echo "#define _GLIBCXX_USE_NANOSLEEP 1" >>confdefs.h\n'
                '    $as_echo "#define _GLIBCXX_USE_SCHED_YIELD 1" >>confdefs.h\n'
                '    $as_echo "#define _GLIBCXX_USE_GETTIMEOFDAY 1" >>confdefs.h\n'
                '    $as_echo "#define _GLIBCXX_USE_DEV_RANDOM 1" >>confdefs.h\n'
                '    $as_echo "#define _GLIBCXX_USE_RANDOM_TR1 1" >>confdefs.h\n'
                '    ;;\n'
            )
            lsc = lsc[:m.start()] + eagle_cross + lsc[m.start():]
            changed = True

        # Force POSIX thread model in libstdc++-v3 on *-eagleos* even if the existing
        # cross-GCC was originally built without --enable-threads=posix.
        if 'eagleos_force_posix_threads' not in lsc:
            m_thr = re.search(r'^[ \t]*case\s+["\']?\$target_thread_file["\']?\s+in\b', lsc, re.MULTILINE)
            if not m_thr:
                raise RuntimeError("target_thread_file case block not found in libstdc++-v3/configure")
            inject = (
                '  # eagleos_force_posix_threads\n'
                '  case "${host}" in *-eagleos*) target_thread_file=posix ;; esac\n'
            )
            lsc = lsc[:m_thr.start()] + inject + lsc[m_thr.start():]
            changed = True

        if changed:
            with open(libstdcxx_cfg, 'w', encoding='utf-8', newline='\n') as f:
                f.write(lsc)
            print(f"  [ok]   {libstdcxx_cfg} (EagleOS C++20 cross-config + POSIX threads)")
        else:
            print(f"  [skip] {libstdcxx_cfg} already patched")

if __name__ == '__main__':
    main()
