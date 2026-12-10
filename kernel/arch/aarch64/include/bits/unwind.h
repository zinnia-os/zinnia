// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <stdint.h>

enum {
    UNWIND_REG_X0 = 0,
    UNWIND_REG_X19 = 19,
    UNWIND_REG_X29 = 29,
    UNWIND_REG_X30 = 30,
    UNWIND_REG_XSP = 31,
    UNWIND_REG_PC = 32,
};

#define UNWIND_NUM_REGS 33
#define UNWIND_REG_SP   UNWIND_REG_XSP
#define UNWIND_REG_FP   UNWIND_REG_X29

#define UNWIND_FP_KNOWS_SP 0

[[gnu::always_inline]]
static inline void arch_unwind_capture(uintptr_t* regs, uintptr_t* pc, uint64_t* valid) {
    asm volatile(
        "adr x9, 1f\n"
        "str x9, [%[pc]]\n"
        "stp x19, x20, [%[regs], #(19 * 8)]\n"
        "stp x21, x22, [%[regs], #(21 * 8)]\n"
        "stp x23, x24, [%[regs], #(23 * 8)]\n"
        "stp x25, x26, [%[regs], #(25 * 8)]\n"
        "stp x27, x28, [%[regs], #(27 * 8)]\n"
        "stp x29, x30, [%[regs], #(29 * 8)]\n"
        "mov x9, sp\n"
        "str x9, [%[regs], #(31 * 8)]\n"
        "1:\n"
        :
        : [regs] "r"(regs), [pc] "r"(pc)
        : "x9", "memory"
    );
    // x19-x30 and sp.
    *valid = ((1ull << 13) - 1) << UNWIND_REG_X19;
}
