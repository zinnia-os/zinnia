objcopy = find_program('objcopy')

efistub_sources = files(
    'elf.c',
    'header.c',
    'lib.c',
    'loader.c',
    'main.c',
    'reloc.c',
)

efistub_c_args = [
    '-ffreestanding',
    '-nostdinc',
    '-fno-stack-protector',
    '-fno-omit-frame-pointer',
]

efistub_objcopy_format = 'unknown'

efistub_lds = meson.current_source_dir() / 'stub.ld'

subdir(target_machine.cpu_family())

efistub_kernel = custom_target(
    'efistub-kernel.o',
    input: kernel,
    output: 'efistub-kernel.o',
    command: [
        objcopy,
        '-I', 'binary',
        '-O', efistub_objcopy_format,
        '--rename-section', '.data=.kernel,alloc,load,readonly,data,contents',
        '@INPUT@',
        '@OUTPUT@',
    ],
)

efistub_elf = executable(
    'efistub.elf',
    sources: [efistub_sources, efistub_kernel],
    include_directories: common_includes,
    c_args: efistub_c_args,
    link_args: [
        '-nostdlib',
        '-Wl,-pie',
        '-Wl,-T,' + efistub_lds,
        '-Wl,--no-dynamic-linker',
        '-Wl,-z,text',
        '-Wl,-z,norelro',
        '-Wl,-z,noexecstack',
        '-Wl,-z,max-page-size=0x1000',
        '-Wl,--build-id=none',
    ],
    link_depends: efistub_lds,
    pie: true,
)

zinnia_efi = custom_target(
    'zinnia.efi',
    input: efistub_elf,
    output: 'zinnia.efi',
    command: [objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'],
    build_by_default: true,
    install: true,
    install_dir: zinnia_bootdir,
)
