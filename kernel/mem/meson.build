kernel_sources += files(
    'alloc.c',
    'amap.c',
    'dma.c',
    'freelist.c',
    'init.c',
    'mmio.c',
    'page.c',
    'pmap.c',
    'shootdown.c',
    'stack.c',
    'stats.c',
    'usercopy.c',
    'vmalloc.c',
    'vma.c',
    'vmo.c',
)

cfg.set10('CONFIG_HAVE_MMU_SPLIT_ROOT', target_machine.cpu_family() == 'aarch64')
