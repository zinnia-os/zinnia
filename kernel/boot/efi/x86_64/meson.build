efistub_sources += files(
    'enter.S',
    'entry.S',
    'paging.c',
)

efistub_c_args += [
    '-mno-red-zone',
    '-masm=intel',
    '-mgeneral-regs-only',
]

efistub_objcopy_format = 'elf64-x86-64'
