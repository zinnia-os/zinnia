// SPDX-License-Identifier: BSD-3-Clause

#include <core/console.h>
#include <core/cpu.h>
#include <core/module.h>
#include <dev/dt/fdt.h>
#include <mem/alloc.h>
#include <mem/mmio.h>

constexpr size_t UTRSTAT = 0x10;
constexpr size_t UTXH = 0x20;
constexpr size_t URHX = 0x24;

constexpr uint32_t UTRSTAT_RXD = 1 << 0;
constexpr uint32_t UTRSTAT_TXBE = 1 << 1;

struct apple_s5l_device {
    struct console con;
    void* regs;
};

static struct apple_s5l_device* apple_s5l_of(struct console* con) {
    return containerof(con, struct apple_s5l_device, con);
}

static void apple_s5l_write(struct console* con, const char* str, size_t size) {
    auto dev = apple_s5l_of(con);
    for (size_t i = 0; i < size; i++) {
        while (!(mmio_read32(dev->regs + UTRSTAT) & UTRSTAT_TXBE))
            cpu_pause();

        if (str[i] == '\n')
            mmio_write32(dev->regs + UTXH, '\r');

        mmio_write32(dev->regs + UTXH, str[i]);
    }
}

static errno_t apple_s5l_fdt_probe(struct fdt_node node, const struct fdt_match* match) {
    // TODO: Hack so only the first device is probed.
    static bool probed;
    if (probed)
        return EEXIST;

    struct apple_s5l_device* dev = mem_alloc(sizeof(*dev), 0);
    if (!dev)
        return ENOMEM;

    auto status = fdt_node_map_reg(node, 0, &dev->regs, nullptr);
    if (status) {
        mem_free(dev, sizeof(*dev));
        return status;
    }

    dev->con = (struct console){
        .name = fdt_node_name(node),
        .priority = CONSOLE_PRIO_SERIAL,
        .flags = CONSOLE_BOOT, // TODO: Boot console for now, fix this in the future.
        .write = apple_s5l_write,
    };
    probed = true;
    console_register(&dev->con);
    return 0;
}

static const struct fdt_match fdt_match_table[] = {
    {.compatible = "apple,s5l-uart", .data = 0},
};
MATCH_TABLE("fdt", fdt_match_table);

static struct fdt_driver apple_s5l_fdt_driver = {
    .name = "apple-s5l-uart",
    .match = fdt_match_table,
    .num_matches = countof(fdt_match_table),
    .probe = apple_s5l_fdt_probe,
};

static errno_t apple_s5l_entry(struct module*) {
    auto status = fdt_driver_register(&apple_s5l_fdt_driver);
    if (status && status != ENODEV)
        return status;

    return 0;
}

errno_t apple_s5l_exit(struct module*) {
    return 0;
}

MODULE_ENTRY(apple_s5l_entry);
MODULE_EXIT(apple_s5l_exit);

MODULE_DESC("Apple S5L UART serial controller");
MODULE_AUTHOR("48cf <me@iretq.dev>");
MODULE_LICENSE("BSD-3-Clause");
MODULE_VERSION("1.0");
