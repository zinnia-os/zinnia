fs = import('fs')

arch = target_machine.cpu_family()

utest_c_args = [
    '-ffreestanding',
    '-nostdinc',
    '-fno-pic',
    '-fno-stack-protector',
]
if arch == 'x86_64'
    utest_c_args += '-masm=intel'
endif

# Userspace tests.
utest_init = executable(
    'init',
    sources: files(
        'user/lib' / arch / 'crt0.S',
        'user/lib/utest.c',
        'user/memory.c',
        'user/system.c',
    ),
    include_directories: include_directories('..', '../include', '../kernel', '../kernel/include'),
    c_args: utest_c_args,
    link_args: [
        '-nostdlib',
        '-static',
        '-Wl,--no-dynamic-linker',
        '-Wl,-z,max-page-size=0x1000',
        '-Wl,-z,noexecstack',
        '-Wl,--build-id=none',
    ],
    pie: false,
)

test_initramfs = custom_target(
    'initramfs.tar',
    input: utest_init,
    output: 'initramfs.tar',
    command: [
        find_program('tar'),
        '--format=ustar',
        '-cf', '@OUTPUT@',
        '-C', '@OUTDIR@',
        'init',
    ],
)

if arch == 'x86_64'
    ovmf_paths = [
        '/usr/share/qemu/ovmf-x86_64-4m.bin',
        '/usr/share/qemu/ovmf-x86_64.bin',
        '/usr/share/ovmf/OVMF.fd',
        '/usr/share/edk2/x64/OVMF.4m.fd',
        '/usr/share/edk2/x64/OVMF.fd',
        '/usr/share/edk2/ovmf/OVMF.fd',
    ]
    efi_boot_file = 'BOOTX64.EFI'
    qemu = [
        find_program('qemu-system-x86_64'),
        '-M', 'q35',
        '-accel', 'kvm',
        '-accel', 'tcg',
    ]
elif arch == 'riscv64'
    ovmf_paths = [
        '/usr/share/edk2/riscv64/RISCV_VIRT_CODE.fd',
        '/usr/share/edk2/riscv/RISCV_VIRT_CODE.fd',
        '/usr/share/qemu-efi-riscv64/RISCV_VIRT_CODE.fd',
    ]
    efi_boot_file = 'BOOTRISCV64.EFI'

    # With ACPI the firmware doesn't pass a device tree.
    qemu = [
        find_program('qemu-system-riscv64'),
        '-M', 'virt,acpi=off',
    ]
endif

# Try to find an OVMF.
ovmf = get_option('ovmf')
if ovmf == ''
    foreach path : ovmf_paths
        if ovmf == '' and fs.is_file(path)
            ovmf = path
        endif
    endforeach
endif
assert(ovmf != '', 'ktest needs an OVMF image, set it with -Dovmf=')

qemu += [
    '-drive', 'if=pflash,unit=0,format=raw,readonly=on,file=' + ovmf,
    '-m', '512M',
    '-smp', '4',
    '-cpu', 'max',
    '-nic', 'none',
    '-display', 'none',
    '-monitor', 'none',
    '-serial', 'stdio',
    '-no-reboot',
]

test_images = {
    'kernel': {
        'cmdline': 'ktest=1 kernel.ktest_boot=0x1234 kernel.ktest_missing=1',
        'files': [],
    },
    'user': {
        'cmdline': 'init=/init initrd=/initramfs.tar',
        'files': [test_initramfs],
    },
}

# Build an ESP with the cmdline file and an initramfs.
foreach name, image : test_images
    conf = configure_file(
        input: 'cmdline.in',
        output: name + '.cmdline',
        configuration: {'CMDLINE': image['cmdline']},
    )

    esp = [
        zinnia_efi.full_path() + '=EFI/BOOT/' + efi_boot_file,
        conf.full_path() + '=EFI/zinnia/cmdline',
    ]

    foreach file : image['files']
        esp += file.full_path() + '=' + fs.name(file.full_path())
    endforeach

    test(
        name,
        python,
        args: [files('run.py'), esp, '--', qemu],
        depends: [zinnia_efi, image['files']],
        protocol: 'tap',
        suite: 'qemu',
        timeout: 60,
        verbose: true,
    )
endforeach
