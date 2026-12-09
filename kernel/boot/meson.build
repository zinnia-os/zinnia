objcopy = find_program('objcopy')
zinnia_bootdir = zinnia_datadir / 'boot'

loader_sources = files(
    'loader/elf.c',
    'loader/lib.c',
    'loader/loader.c',
)

loader_c_args = [
    '-ffreestanding',
    '-nostdinc',
    '-fno-stack-protector',
    '-fno-omit-frame-pointer',
]

loader_objcopy_format = 'unknown'

subdir('loader' / target_machine.cpu_family())

loader_kernel = custom_target(
    'loader-kernel.o',
    input: kernel,
    output: 'loader-kernel.o',
    command: [
        objcopy,
        '-I', 'binary',
        '-O', loader_objcopy_format,
        '--rename-section', '.data=.kernel,alloc,load,readonly,data,contents',
        '@INPUT@',
        '@OUTPUT@',
    ],
)

if get_option('efistub').allowed()
    subdir('efi')
endif

if get_option('limine').allowed()
    subdir('limine')
endif
