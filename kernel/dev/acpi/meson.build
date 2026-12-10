have_acpi = target_machine.cpu_family() in ['aarch64', 'riscv64', 'x86_64']
cfg.set10('CONFIG_HAVE_ACPI', have_acpi)
if not have_acpi
    subdir_done()
endif

uacpi = subproject('uacpi')
kernel_c_args += ['-DUACPI_SIZED_FREES']

kernel_sources += uacpi.get_variable('sources')
kernel_sources += files(
    'driver.c',
    'init.c',
    'mcfg.c',
    'resource.c',
    'uacpi_glue.c',
)

kernel_includes += uacpi.get_variable('includes')
kernel_includes += include_directories('include')

kernel_c_args += [
    '-DUACPI_FORMATTED_LOGGING',
    '-DUACPI_OVERRIDE_TYPES',
]
