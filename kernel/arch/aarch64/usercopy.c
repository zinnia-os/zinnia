// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/asm.h>
#include <arch/aarch64/cpu.h>
#include <core/compiler.h>
#include <mem/usercopy.h>

void arch_usercopy_allow(bool state) {
    if (!aarch64_has_pan)
        return;

    if (state)
        asm_pan_set(0);
    else
        asm_pan_set(1);
}

extern void aarch64_read_start();
extern void aarch64_read_end();
extern void aarch64_read_fault();

static const struct usercopy_region read_region = {
    .start_ip = aarch64_read_start,
    .end_ip = aarch64_read_end,
    .fault_ip = aarch64_read_fault,
};

DEFINE_ASM_FUNC(
    arch_usercopy_read,
    "    adrp x4, %c[region]\n"
    "    add x4, x4, :lo12:%c[region]\n"
    "    str x4, [x3]\n"

    ".global aarch64_read_start\n"
    "aarch64_read_start:\n"
    "    cbz x2, 2f\n"
    "1:\n"
    "    ldrb w4, [x1], #1\n"
    "    strb w4, [x0], #1\n"
    "    subs x2, x2, #1\n"
    "    b.ne 1b\n"
    "2:\n"

    ".global aarch64_read_end\n"
    "aarch64_read_end:\n"
    "    str xzr, [x3]\n"
    "    mov x0, #1\n"
    "    ret\n"

    ".global aarch64_read_fault\n"
    "aarch64_read_fault:\n"
    "    str xzr, [x3]\n"
    "    mov x0, #0\n"
    "    ret\n",
    [region] "S"(&read_region)
);

extern void aarch64_write_start();
extern void aarch64_write_end();
extern void aarch64_write_fault();

static const struct usercopy_region write_region = {
    .start_ip = aarch64_write_start,
    .end_ip = aarch64_write_end,
    .fault_ip = aarch64_write_fault,
};

DEFINE_ASM_FUNC(
    arch_usercopy_write,
    "    adrp x4, %c[region]\n"
    "    add x4, x4, :lo12:%c[region]\n"
    "    str x4, [x3]\n"

    ".global aarch64_write_start\n"
    "aarch64_write_start:\n"
    "    cbz x2, 2f\n"
    "1:\n"
    "    ldrb w4, [x1], #1\n"
    "    strb w4, [x0], #1\n"
    "    subs x2, x2, #1\n"
    "    b.ne 1b\n"
    "2:\n"

    ".global aarch64_write_end\n"
    "aarch64_write_end:\n"
    "    str xzr, [x3]\n"
    "    mov x0, #1\n"
    "    ret\n"

    ".global aarch64_write_fault\n"
    "aarch64_write_fault:\n"
    "    str xzr, [x3]\n"
    "    mov x0, #0\n"
    "    ret\n",
    [region] "S"(&write_region)
);

extern void aarch64_strlen_start();
extern void aarch64_strlen_end();
extern void aarch64_strlen_fault();

static const struct usercopy_region strlen_region = {
    .start_ip = aarch64_strlen_start,
    .end_ip = aarch64_strlen_end,
    .fault_ip = aarch64_strlen_fault,
};

DEFINE_ASM_FUNC(
    arch_usercopy_strlen,
    "    adrp x4, %c[region]\n"
    "    add x4, x4, :lo12:%c[region]\n"
    "    str x4, [x3]\n"

    ".global aarch64_strlen_start\n"
    "aarch64_strlen_start:\n"
    "    mov x4, #0\n"
    "1:\n"
    "    cmp x4, x1\n"
    "    b.eq 2f\n"
    "    ldrb w5, [x0, x4]\n"
    "    cbz w5, 2f\n"
    "    add x4, x4, #1\n"
    "    b 1b\n"
    "2:\n"
    "    str x4, [x2]\n"

    ".global aarch64_strlen_end\n"
    "aarch64_strlen_end:\n"
    "    str xzr, [x3]\n"
    "    mov x0, #1\n"
    "    ret\n"

    ".global aarch64_strlen_fault\n"
    "aarch64_strlen_fault:\n"
    "    str xzr, [x3]\n"
    "    mov x0, #0\n"
    "    ret\n",
    [region] "S"(&strlen_region)
);
