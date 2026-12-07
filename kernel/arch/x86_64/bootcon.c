// SPDX-License-Identifier: BSD-3-Clause

#include <arch/x86_64/asm.h>
#include <core/console.h>
#include <core/cpu.h>
#include <core/init.h>
#include <core/initgraph.h>

constexpr uint16_t COM1_PORT = 0x3F8;

constexpr uint8_t REG_DATA = 0;
constexpr uint8_t REG_IER = 1;
constexpr uint8_t REG_FCR = 2;
constexpr uint8_t REG_LCR = 3;
constexpr uint8_t REG_MCR = 4;
constexpr uint8_t REG_LSR = 5;

constexpr uint8_t LSR_THR_EMPTY = 0x20;

static void com1_write(struct console*, const char* buf, size_t count) {
    for (size_t i = 0; i < count; i++) {
        while (!(asm_inb(COM1_PORT + REG_LSR) & LSR_THR_EMPTY))
            cpu_pause();
        asm_outb(COM1_PORT + REG_DATA, buf[i]);
    }
}

static struct console com1_con = {
    .name = "com1",
    .priority = CONSOLE_PRIO_SERIAL,
    .flags = CONSOLE_BOOT,
    .write = com1_write,
};

[[__init]]
static void com1_bootcon_init(struct boot_info*) {
    if (!console_boot_enabled(com1_con.name))
        return;

    asm_outb(COM1_PORT + REG_IER, 0x00);
    asm_outb(COM1_PORT + REG_LCR, 0x80);
    asm_outb(COM1_PORT + REG_DATA, 0x01);
    asm_outb(COM1_PORT + REG_IER, 0x00);
    asm_outb(COM1_PORT + REG_LCR, 0x03);
    asm_outb(COM1_PORT + REG_FCR, 0xC7);

    asm_outb(COM1_PORT + REG_MCR, 0x1E);
    asm_outb(COM1_PORT + REG_DATA, 0xAE);
    if (asm_inb(COM1_PORT + REG_DATA) != 0xAE)
        return;

    asm_outb(COM1_PORT + REG_MCR, 0x03);
    console_register(&com1_con);
}
INIT_TASK(com1_bootcon_stage, "arch.x86_64.bootcon", com1_bootcon_init);
INIT_ENTAILS(com1_bootcon_stage, console_stage);
