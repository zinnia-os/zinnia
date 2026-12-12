// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "i8042: " fmt

#include <arch/x86_64/apic.h>
#include <arch/x86_64/asm.h>
#include <core/cmdline.h>
#include <core/cpu.h>
#include <core/irq.h>
#include <core/print.h>
#include <core/ringbuf.h>
#include <core/utils.h>
#include <core/workqueue.h>
#include <dev/input/input.h>
#include <sync/spin.h>
#include <stdcountof.h>

constexpr uint16_t DATA_PORT = 0x60;
constexpr uint16_t STATUS_PORT = 0x64;
constexpr uint16_t CMD_PORT = 0x64;

constexpr uint8_t STATUS_OUTPUT_FULL = 1 << 0;
constexpr uint8_t STATUS_INPUT_FULL = 1 << 1;
constexpr uint8_t STATUS_MOUSE_DATA = 1 << 5;

constexpr uint8_t CMD_READ_CONFIG = 0x20;
constexpr uint8_t CMD_WRITE_CONFIG = 0x60;
constexpr uint8_t CMD_DISABLE_PORT2 = 0xA7;
constexpr uint8_t CMD_ENABLE_PORT2 = 0xA8;
constexpr uint8_t CMD_DISABLE_PORT1 = 0xAD;
constexpr uint8_t CMD_ENABLE_PORT1 = 0xAE;
constexpr uint8_t CMD_WRITE_PORT2 = 0xD4;

constexpr uint8_t CFG_PORT1_IRQ = 1 << 0;
constexpr uint8_t CFG_PORT2_IRQ = 1 << 1;
constexpr uint8_t CFG_PORT1_TRANSLATION = 1 << 6;

constexpr uint8_t DEV_RESET = 0xFF;
constexpr uint8_t DEV_ENABLE_SCANNING = 0xF4;
constexpr uint8_t DEV_SET_DEFAULTS = 0xF6;

constexpr size_t PORT_BUF_SIZE = 64;
constexpr size_t WAIT_SPINS = 100'000;
constexpr uint8_t KBD_IRQ = 1;
constexpr uint8_t AUX_IRQ = 12;

constexpr uint8_t SCANCODE_E0_PREFIX = 0xE0;
constexpr uint8_t SCANCODE_RELEASE = 1 << 7;

constexpr size_t MOUSE_PACKET_LEN = 3;

enum mouse_flags : uint8_t {
    MOUSE_LEFT = 1 << 0,
    MOUSE_RIGHT = 1 << 1,
    MOUSE_MIDDLE = 1 << 2,
    MOUSE_ALWAYS_ONE = 1 << 3,
    MOUSE_X_SIGN = 1 << 4,
    MOUSE_Y_SIGN = 1 << 5,
    MOUSE_X_OVERFLOW = 1 << 6,
    MOUSE_Y_OVERFLOW = 1 << 7,
};

struct i8042_port {
    struct irq_handler handler;
    struct spinlock lock;
    struct ringbuf buf;
    struct input_dev dev;
    bool aux;
    void (*process)(struct i8042_port* port, uint8_t byte);

    bool e0_prefix;
    uint8_t packet[3];
    uint8_t packet_len;
    uint8_t prev_buttons;
};

static bool ps2_enabled = true;
static void ps2_option(bool opt) {
    ps2_enabled = opt;
}
CMDLINE_OPTION("x86_64.ps2", "PS/2 keyboard and mouse", ps2_option);

static const uint16_t scancode_table[128] = {
    [0x01] = KEY_ESC,      [0x02] = KEY_1,          [0x03] = KEY_2,          [0x04] = KEY_3,
    [0x05] = KEY_4,        [0x06] = KEY_5,          [0x07] = KEY_6,          [0x08] = KEY_7,
    [0x09] = KEY_8,        [0x0A] = KEY_9,          [0x0B] = KEY_0,          [0x0C] = KEY_MINUS,
    [0x0D] = KEY_EQUAL,    [0x0E] = KEY_BACKSPACE,  [0x0F] = KEY_TAB,        [0x10] = KEY_Q,
    [0x11] = KEY_W,        [0x12] = KEY_E,          [0x13] = KEY_R,          [0x14] = KEY_T,
    [0x15] = KEY_Y,        [0x16] = KEY_U,          [0x17] = KEY_I,          [0x18] = KEY_O,
    [0x19] = KEY_P,        [0x1A] = KEY_LEFTBRACE,  [0x1B] = KEY_RIGHTBRACE, [0x1C] = KEY_ENTER,
    [0x1D] = KEY_LEFTCTRL, [0x1E] = KEY_A,          [0x1F] = KEY_S,          [0x20] = KEY_D,
    [0x21] = KEY_F,        [0x22] = KEY_G,          [0x23] = KEY_H,          [0x24] = KEY_J,
    [0x25] = KEY_K,        [0x26] = KEY_L,          [0x27] = KEY_SEMICOLON,  [0x28] = KEY_APOSTROPHE,
    [0x29] = KEY_GRAVE,    [0x2A] = KEY_LEFTSHIFT,  [0x2B] = KEY_BACKSLASH,  [0x2C] = KEY_Z,
    [0x2D] = KEY_X,        [0x2E] = KEY_C,          [0x2F] = KEY_V,          [0x30] = KEY_B,
    [0x31] = KEY_N,        [0x32] = KEY_M,          [0x33] = KEY_COMMA,      [0x34] = KEY_DOT,
    [0x35] = KEY_SLASH,    [0x36] = KEY_RIGHTSHIFT, [0x37] = KEY_KPASTERISK, [0x38] = KEY_LEFTALT,
    [0x39] = KEY_SPACE,    [0x3A] = KEY_CAPSLOCK,   [0x3B] = KEY_F1,         [0x3C] = KEY_F2,
    [0x3D] = KEY_F3,       [0x3E] = KEY_F4,         [0x3F] = KEY_F5,         [0x40] = KEY_F6,
    [0x41] = KEY_F7,       [0x42] = KEY_F8,         [0x43] = KEY_F9,         [0x44] = KEY_F10,
    [0x45] = KEY_NUMLOCK,  [0x46] = KEY_SCROLLLOCK, [0x47] = KEY_KP7,        [0x48] = KEY_KP8,
    [0x49] = KEY_KP9,      [0x4A] = KEY_KPMINUS,    [0x4B] = KEY_KP4,        [0x4C] = KEY_KP5,
    [0x4D] = KEY_KP6,      [0x4E] = KEY_KPPLUS,     [0x4F] = KEY_KP1,        [0x50] = KEY_KP2,
    [0x51] = KEY_KP3,      [0x52] = KEY_KP0,        [0x53] = KEY_KPDOT,      [0x57] = KEY_F11,
    [0x58] = KEY_F12,
};

static const uint16_t e0_scancode_table[128] = {
    [0x1C] = KEY_KPENTER,
    [0x1D] = KEY_RIGHTCTRL,
    [0x35] = KEY_KPSLASH,
    [0x37] = KEY_SYSRQ,
    [0x38] = KEY_RIGHTALT,
    [0x47] = KEY_HOME,
    [0x48] = KEY_UP,
    [0x49] = KEY_PAGEUP,
    [0x4B] = KEY_LEFT,
    [0x4D] = KEY_RIGHT,
    [0x4F] = KEY_END,
    [0x50] = KEY_DOWN,
    [0x51] = KEY_PAGEDOWN,
    [0x52] = KEY_INSERT,
    [0x53] = KEY_DELETE,
    [0x5B] = KEY_LEFTMETA,
    [0x5C] = KEY_RIGHTMETA,
};

static void wait_input() {
    for (size_t i = 0; i < WAIT_SPINS; i++) {
        if (!(asm_inb(STATUS_PORT) & STATUS_INPUT_FULL))
            return;
        cpu_pause();
    }
}

static bool wait_output() {
    for (size_t i = 0; i < WAIT_SPINS; i++) {
        if (asm_inb(STATUS_PORT) & STATUS_OUTPUT_FULL)
            return true;
        cpu_pause();
    }
    return false;
}

static void send_command(uint8_t cmd) {
    wait_input();
    asm_outb(CMD_PORT, cmd);
}

static void send_data(uint8_t data) {
    wait_input();
    asm_outb(DATA_PORT, data);
}

static uint8_t read_data() {
    wait_output();
    return asm_inb(DATA_PORT);
}

static void discard_response() {
    if (wait_output())
        asm_inb(DATA_PORT);
}

static void flush_output() {
    for (size_t i = 0; i < 256; i++) {
        if (!(asm_inb(STATUS_PORT) & STATUS_OUTPUT_FULL))
            break;
        asm_inb(DATA_PORT);
    }
}

static void send_mouse_byte(uint8_t byte) {
    send_command(CMD_WRITE_PORT2);
    send_data(byte);
}

static void controller_enable_irqs() {
    flush_output();
    send_command(CMD_READ_CONFIG);
    uint8_t config = read_data();
    config |= CFG_PORT1_IRQ | CFG_PORT2_IRQ;
    send_command(CMD_WRITE_CONFIG);
    send_data(config);
}

static void kbd_process(struct i8042_port* port, uint8_t scancode) {
    if (scancode == SCANCODE_E0_PREFIX) {
        port->e0_prefix = true;
        return;
    }

    const bool release = scancode & SCANCODE_RELEASE;
    const uint8_t index = scancode & ~SCANCODE_RELEASE;

    uint16_t keycode;
    if (port->e0_prefix) {
        port->e0_prefix = false;
        keycode = e0_scancode_table[index];
    } else {
        keycode = scancode_table[index];
    }

    if (keycode) {
        input_report(&port->dev, EV_KEY, keycode, release ? 0 : 1);
        input_report(&port->dev, EV_SYN, SYN_REPORT, 0);
    }
}

static void mouse_process(struct i8042_port* port, uint8_t byte) {
    if (port->packet_len == 0 && !(byte & MOUSE_ALWAYS_ONE))
        return;

    port->packet[port->packet_len++] = byte;
    if (port->packet_len < MOUSE_PACKET_LEN)
        return;
    port->packet_len = 0;

    const uint8_t flags = port->packet[0];
    if (flags & (MOUSE_X_OVERFLOW | MOUSE_Y_OVERFLOW))
        return;

    const uint8_t buttons = flags & (MOUSE_LEFT | MOUSE_RIGHT | MOUSE_MIDDLE);

    int32_t dx = port->packet[1];
    int32_t dy = port->packet[2];
    if (flags & MOUSE_X_SIGN)
        dx -= 256;
    if (flags & MOUSE_Y_SIGN)
        dy -= 256;
    dy = -dy;

    const uint8_t changed = buttons ^ port->prev_buttons;
    if (changed & MOUSE_LEFT)
        input_report(&port->dev, EV_KEY, BTN_LEFT, !!(buttons & MOUSE_LEFT));
    if (changed & MOUSE_RIGHT)
        input_report(&port->dev, EV_KEY, BTN_RIGHT, !!(buttons & MOUSE_RIGHT));
    if (changed & MOUSE_MIDDLE)
        input_report(&port->dev, EV_KEY, BTN_MIDDLE, !!(buttons & MOUSE_MIDDLE));
    port->prev_buttons = buttons;

    if (dx)
        input_report(&port->dev, EV_REL, REL_X, dx);
    if (dy)
        input_report(&port->dev, EV_REL, REL_Y, dy);

    if (dx || dy || changed)
        input_report(&port->dev, EV_SYN, SYN_REPORT, 0);
}

static enum irq_status port_raise(struct irq_handler* self) {
    struct i8042_port* port = containerof(self, struct i8042_port, handler);

    const uint8_t status = asm_inb(STATUS_PORT);
    if (!(status & STATUS_OUTPUT_FULL) || !!(status & STATUS_MOUSE_DATA) != port->aux)
        return IRQ_STATUS_IGNORED;
    const uint8_t byte = asm_inb(DATA_PORT);

    spin_lock(&port->lock);
    ringbuf_write(&port->buf, &byte, 1);
    spin_unlock(&port->lock);
    return IRQ_STATUS_WAKE_THREAD;
}

static void port_thread(struct irq_handler* self) {
    struct i8042_port* port = containerof(self, struct i8042_port, handler);

    while (true) {
        uint8_t bytes[16];
        spin_lock(&port->lock);
        const size_t n = ringbuf_read(&port->buf, bytes, sizeof(bytes));
        spin_unlock(&port->lock);
        if (!n)
            break;
        for (size_t i = 0; i < n; i++)
            port->process(port, bytes[i]);
    }
}

static struct i8042_port kbd_port = {
    .aux = false,
    .process = kbd_process,
};

static struct i8042_port mouse_port = {
    .aux = true,
    .process = mouse_process,
};

static errno_t port_attach(struct i8042_port* port, uint8_t isa_irq, const char* name) {
    uint32_t gsi = isa_irq;
    enum irq_trigger_mode trigger = IRQ_TRIGGER_EDGE;
    enum irq_polarity polarity = IRQ_POLARITY_HIGH;
    irq_isa_override(isa_irq, &gsi, &trigger, &polarity);

    struct irq_line* line;
    errno_t status = irq_get_gsi(gsi, &line);
    if (status)
        return status;

    spin_init(&port->lock);
    status = ringbuf_init(&port->buf, PORT_BUF_SIZE);
    if (status)
        return status;

    port->handler.raise = port_raise;
    port->handler.thread = port_thread;
    status = irq_line_attach_task(line, &port->handler, name);
    if (status) {
        ringbuf_fini(&port->buf);
        return status;
    }

    irq_line_program(line, trigger, polarity);
    line->unmask(line);
    return 0;
}

static void i8042_init(struct boot_info* info) {
    if (!ps2_enabled)
        return;

    send_command(CMD_DISABLE_PORT1);
    send_command(CMD_DISABLE_PORT2);
    flush_output();

    send_command(CMD_READ_CONFIG);
    uint8_t config = read_data();
    config &= ~(CFG_PORT1_IRQ | CFG_PORT2_IRQ);
    config |= CFG_PORT1_TRANSLATION;
    send_command(CMD_WRITE_CONFIG);
    send_data(config);

    send_command(CMD_ENABLE_PORT1);
    send_command(CMD_ENABLE_PORT2);

    send_data(DEV_RESET);
    discard_response();
    flush_output();

    send_mouse_byte(DEV_RESET);
    discard_response();
    discard_response();
    discard_response();

    send_data(DEV_SET_DEFAULTS);
    discard_response();
    send_data(DEV_ENABLE_SCANNING);
    discard_response();

    send_mouse_byte(DEV_SET_DEFAULTS);
    discard_response();
    send_mouse_byte(DEV_ENABLE_SCANNING);
    discard_response();

    flush_output();

    const struct input_id kbd_id = {.bustype = BUS_I8042, .vendor = 0x0001, .product = 0x0001, .version = 0x0001};
    input_dev_init(&kbd_port.dev, "PS/2 Keyboard", &kbd_id);
    input_set_capability(&kbd_port.dev, EV_SYN, SYN_REPORT);
    input_set_capability(&kbd_port.dev, EV_MSC, 0);
    for (size_t i = 0; i < countof(scancode_table); i++) {
        if (scancode_table[i])
            input_set_capability(&kbd_port.dev, EV_KEY, scancode_table[i]);
        if (e0_scancode_table[i])
            input_set_capability(&kbd_port.dev, EV_KEY, e0_scancode_table[i]);
    }

    errno_t status = input_dev_register(&kbd_port.dev);
    if (status)
        log_err("Unable to register the keyboard (%i)\n", status);
    else if ((status = port_attach(&kbd_port, KBD_IRQ, "i8042-kbd")))
        log_warn("Keyboard IRQ %hhu not available (%i)\n", KBD_IRQ, status);

    const struct input_id mouse_id = {.bustype = BUS_I8042, .vendor = 0x0002, .product = 0x0001, .version = 0x0001};
    input_dev_init(&mouse_port.dev, "PS/2 Generic Mouse", &mouse_id);
    input_set_capability(&mouse_port.dev, EV_SYN, SYN_REPORT);
    input_set_capability(&mouse_port.dev, EV_REL, REL_X);
    input_set_capability(&mouse_port.dev, EV_REL, REL_Y);
    input_set_capability(&mouse_port.dev, EV_KEY, BTN_LEFT);
    input_set_capability(&mouse_port.dev, EV_KEY, BTN_RIGHT);
    input_set_capability(&mouse_port.dev, EV_KEY, BTN_MIDDLE);

    status = input_dev_register(&mouse_port.dev);
    if (status)
        log_err("Unable to register the mouse (%i)\n", status);
    else if ((status = port_attach(&mouse_port, AUX_IRQ, "i8042-aux")))
        log_warn("Mouse IRQ %hhu not available (%i)\n", AUX_IRQ, status);

    controller_enable_irqs();

    log("Keyboard and mouse initialized\n");
}

INIT_TASK(i8042_stage, "dev.input.i8042", i8042_init);
INIT_DEPENDS(i8042_stage, input_stage, ioapic_stage, workqueue_stage);
