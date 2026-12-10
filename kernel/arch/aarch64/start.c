// SPDX-License-Identifier: BSD-3-Clause

#include <core/compiler.h>
#include <core/init.h>

void _start();

DEFINE_ASM_FUNC_SECTION(
    _start,
    ".init.text",
    "msr spsel, #1\n"
    "adrp x0, %c[stack]\n"
    "add x0, x0, :lo12:%c[stack]\n"
    "mov sp, x0\n"
    "mov x29, xzr\n"
    "mov x30, xzr\n"
    "b %c[entry]\n",
    [stack] "S"(__ld_stack_top),
    [entry] "S"(kernel_entry)
);
