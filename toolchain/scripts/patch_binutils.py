#!/usr/bin/env python3
"""Idempotently patch GNU Binutils (2.42-2.46) for target x86_64-eagleos."""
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
        sys.exit("Usage: patch_binutils.py <binutils-src-dir>")
    src = sys.argv[1]

    insert_regex_once(
        os.path.join(src, 'config.sub'),
        r'haiku\*\s*\|',
        ' eagleos* |',
        after=True
    )

    bfd_snippet = (
        "  x86_64-*-eagleos*)\n"
        "    targ_defvec=x86_64_elf64_vec\n"
        "    targ_selvecs=i386_elf32_vec\n"
        "    want64=true\n"
        "    ;;\n"
    )
    insert_regex_once(
        os.path.join(src, 'bfd/config.bfd'),
        r'^[ \t]*x86_64-\*-elf\*[^\n]*\)',
        bfd_snippet,
        after=False
    )

    insert_regex_once(
        os.path.join(src, 'gas/configure.tgt'),
        r'^[ \t]*i386-\*-elf\*[^\n]*\)|^[ \t]*i386-\*-elfiamcu[^\n]*\)',
        '  i386-*-eagleos*)\t\t\tfmt=elf ;;\n',
        after=False
    )

    ld_snippet = (
        "x86_64-*-eagleos*)\n"
        "\t\t\ttarg_emul=elf_x86_64\n"
        "\t\t\t;;\n"
    )
    insert_regex_once(
        os.path.join(src, 'ld/configure.tgt'),
        r'^[ \t]*x86_64-\*-elf\*[^\n]*\)',
        ld_snippet,
        after=False
    )

if __name__ == '__main__':
    main()
