kernel_sources += files(
    'clock.c',
    'cmdline.c',
    'console.c',
    'guid.c',
    'initgraph.c',
    'iovec.c',
    'irq.c',
    'ksyms.c',
    'lfhash.c',
    'lfqueue.c',
    'lfstack.c',
    'main.c',
    'md5.c',
    'module.c',
    'panic.c',
    'percpu.c',
    'print.c',
    'radix.c',
    'random.c',
    'ringbuf.c',
    'runtime.c',
    'stdlib.c',
    'string.c',
    'timer.c',
    'tunable.c',
    'unwind.c',
    'workqueue.c',
)

if not get_option('limine').allowed()
    kernel_sources += files('entry.c')
endif
