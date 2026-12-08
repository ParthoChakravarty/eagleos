#!/usr/bin/env python3
"""Install EagleOS sysdeps into an upstream mlibc source tree."""
import os
import re
import shutil
import sys

def main():
    if len(sys.argv) != 3:
        sys.exit("Usage: patch_mlibc.py <mlibc-src-dir> <eagleos-sysdeps-dir>")

    mlibc_src = os.path.abspath(sys.argv[1])
    eagle_src = os.path.abspath(sys.argv[2])
    dst_sysdep = os.path.join(mlibc_src, 'sysdeps', 'eagleos')

    if os.path.exists(dst_sysdep):
        shutil.rmtree(dst_sysdep)
    shutil.copytree(eagle_src, dst_sysdep)

    abi_src = os.path.join(mlibc_src, 'abis', 'linux')
    abi_dst = os.path.join(dst_sysdep, 'include', 'abi-bits')
    os.makedirs(abi_dst, exist_ok=True)

    collected_headers = set()
    if os.path.isdir(abi_src):
        for fn in sorted(os.listdir(abi_src)):
            if fn.endswith('.h') and os.path.isfile(os.path.join(abi_src, fn)):
                shutil.copy2(os.path.join(abi_src, fn), os.path.join(abi_dst, fn))
                collected_headers.add(fn)

    mlibc_abi = os.path.join(mlibc_src, 'abis', 'mlibc')
    if os.path.isdir(mlibc_abi):
        for fn in sorted(os.listdir(mlibc_abi)):
            dst_f = os.path.join(abi_dst, fn)
            if fn.endswith('.h') and os.path.isfile(os.path.join(mlibc_abi, fn)) and not os.path.exists(dst_f):
                shutil.copy2(os.path.join(mlibc_abi, fn), dst_f)
                collected_headers.add(fn)

    meson_path = os.path.join(mlibc_src, 'meson.build')
    with open(meson_path, 'r', encoding='utf-8') as f:
        root_meson = f.read()

    # Detect whether upstream mlibc uses rtld_sources/rtld_include_dirs or rtdl_sources/rtdl_include_dirs
    rtld_prefix = 'rtld' if 'rtld_include_dirs' in root_meson else 'rtdl'

    # Detect how upstream mlibc toggles optional subsystems in sysdeps
    opt_header = ""
    if 'sysdep_supported_options' in root_meson:
        opt_header = (
            "sysdep_supported_options = {\n"
            "    'posix': true,\n"
            "    'linux': false,\n"
            "    'glibc': true,\n"
            "    'bsd': true,\n"
            "}\n\n"
        )

    sysdep_meson = os.path.join(dst_sysdep, 'meson.build')
    with open(sysdep_meson, 'r', encoding='utf-8') as f:
        sm = f.read()

    if rtld_prefix == 'rtdl':
        sm = sm.replace('rtld_sources', 'rtdl_sources')

    abi_install_lines = "\n".join(
        f"        'include/abi-bits/{h}'," for h in sorted(collected_headers)
    )
    new_install_block = (
        "    install_headers(\n"
        f"{abi_install_lines}\n"
        "        subdir: 'abi-bits'\n"
        "    )"
    )
    if '    # @EAGLEOS_ABI_HEADERS@' in sm:
        sm = sm.replace('    # @EAGLEOS_ABI_HEADERS@', new_install_block, 1)
    else:
        sm, count = re.subn(
            r"    install_headers\(\s*'include/abi-bits/.*?subdir:\s*'abi-bits'[^\)]*\)",
            new_install_block,
            sm,
            flags=re.DOTALL
        )
        if count == 0:
            raise RuntimeError("Could not inject abi-bits install_headers block in sysdeps/eagleos/meson.build")

    with open(sysdep_meson, 'w', encoding='utf-8', newline='\n') as f:
        f.write(opt_header + sm)
    print(f"  [ok]   Updated {sysdep_meson} with {len(collected_headers)} abi-bits headers ({rtld_prefix})")

    dso_flags_block = (
        "\tinternal_conf.set10('MLIBC_MAP_DSO_SEGMENTS', true)\n"
        "\tinternal_conf.set10('MLIBC_MMAP_ALLOCATE_DSO', true)\n"
        "\tinternal_conf.set10('MLIBC_MAP_FILE_WINDOWS', true)\n"
    )
    if "'eagleos'" in root_meson:
        # Upgrade existing eagleos dispatch block with dynamic DSO flags if missing.
        m_eag = re.search(
            r"(host_machine\.system\(\)\s*==\s*'eagleos'.*?)([ \t]*subdir\('sysdeps/eagleos'\))",
            root_meson,
            flags=re.DOTALL,
        )
        if m_eag and "MLIBC_MAP_DSO_SEGMENTS" not in m_eag.group(1):
            root_meson = (
                root_meson[:m_eag.start(2)]
                + dso_flags_block
                + root_meson[m_eag.start(2):]
            )
            with open(meson_path, 'w', encoding='utf-8', newline='\n') as f:
                f.write(root_meson)
            print(f"  [ok]   Upgraded {meson_path} with MLIBC_MAP_DSO_SEGMENTS + MLIBC_MMAP_ALLOCATE_DSO")
        else:
            print(f"  [skip] {meson_path} already patched")
    elif "subdir('sysdeps/' + host_machine.system())" in root_meson:
        print(f"  [ok]   {meson_path} auto-discovers sysdeps/eagleos")
    else:
        m = re.search(r"^([ \t]*)(el)?(if\s+host_machine\.system\(\)\s*==\s*'linux')", root_meson, re.MULTILINE)
        if not m:
            raise RuntimeError(f"Could not locate host_machine.system() dispatch in {meson_path}")
        indent = m.group(1)
        kw = 'elif' if m.group(2) else 'if'
        snippet = (
            f"{indent}{kw} host_machine.system() == 'eagleos'\n"
            f"{indent}\t{rtld_prefix}_include_dirs += include_directories('sysdeps/eagleos/include')\n"
            f"{indent}\tlibc_include_dirs += include_directories('sysdeps/eagleos/include')\n"
            f"{indent}\tinternal_conf.set10('MLIBC_MAP_DSO_SEGMENTS', true)\n"
            f"{indent}\tinternal_conf.set10('MLIBC_MMAP_ALLOCATE_DSO', true)\n"
            f"{indent}\tinternal_conf.set10('MLIBC_MAP_FILE_WINDOWS', true)\n"
            f"{indent}\tsubdir('sysdeps/eagleos')\n"
            f"{indent}el{m.group(3)}"
        )
        root_meson = root_meson[:m.start()] + snippet + root_meson[m.end():]
        with open(meson_path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(root_meson)
        print(f"  [ok]   {meson_path}")

    print(f"  [ok]   Installed EagleOS sysdeps into {dst_sysdep}")

if __name__ == '__main__':
    main()
