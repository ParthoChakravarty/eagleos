#!/usr/bin/env python3
"""Idempotently patch GNU GCC (14.x-15.x) for target x86_64-eagleos (static + dynamic/PIE)."""
import os
import re
import sys

def insert_regex_once(path, pattern, snippet, after=False):
    with open(path, 'r', encoding='utf-8') as f:
        data = f.read()
    if 'eagleos' in data:
        print(f"  [skip] {path} already patched")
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
            '#define LIB_SPEC "-lc"\n\n'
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

    # libgcc builds crtbegin/crtend (regular, shared/PIE S, and static T); mlibc provides crt0/Scrt0/crti/crtn.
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

if __name__ == '__main__':
    main()
