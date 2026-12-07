kernel_sources += files(
    'futex.c',
    'process.c',
    'ptimer.c',
    'sched.c',
    'signal.c',
)

if kconfig.get('CONFIG_SCHED_DUMB', 'n') == 'y'
    kernel_sources += files('sched_dumb.c')
endif
