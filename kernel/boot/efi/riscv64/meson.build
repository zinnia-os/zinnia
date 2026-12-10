efistub_sources += files(
    'enter.S',
    'entry.S',
    'paging.c',
)

efistub_c_args += [
    '-march=rv64imac_zicsr_zifencei',
    '-mabi=lp64',
    '-mcmodel=medany',
]

efistub_objcopy_format = 'elf64-littleriscv'
