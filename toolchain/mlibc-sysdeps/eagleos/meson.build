rtld_sources += files(
    'generic/generic.cpp'
)

libc_sources += files(
    'generic/entry.cpp',
    'generic/generic.cpp',
    'generic/thread.cpp',
    'crt-x86_64/thread_entry.S'
)

if not no_headers
    install_headers(
        'include/eagleos/syscall.h',
        subdir: 'eagleos'
    )
    # @EAGLEOS_ABI_HEADERS@
endif

if not headers_only
    crt0 = custom_target('crt0',
        build_by_default: true,
        command: c_compiler.cmd_array() + ['-c', '-o', '@OUTPUT@', '@INPUT@'],
        input: 'crt-x86_64/crt0.S',
        output: 'crt0.o',
        install: true,
        install_dir: get_option('libdir')
    )
    scrt0 = custom_target('Scrt0',
        build_by_default: true,
        command: c_compiler.cmd_array() + ['-fPIE', '-c', '-o', '@OUTPUT@', '@INPUT@'],
        input: 'crt-x86_64/Scrt0.S',
        output: 'Scrt0.o',
        install: true,
        install_dir: get_option('libdir')
    )
    crti = custom_target('crti',
        build_by_default: true,
        command: c_compiler.cmd_array() + ['-c', '-o', '@OUTPUT@', '@INPUT@'],
        input: 'crt-x86_64/crti.S',
        output: 'crti.o',
        install: true,
        install_dir: get_option('libdir')
    )
    crtn = custom_target('crtn',
        build_by_default: true,
        command: c_compiler.cmd_array() + ['-c', '-o', '@OUTPUT@', '@INPUT@'],
        input: 'crt-x86_64/crtn.S',
        output: 'crtn.o',
        install: true,
        install_dir: get_option('libdir')
    )
endif
