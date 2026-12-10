// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <stdint.h> // IWYU pragma: keep

#define asm_msr(reg, value) asm volatile("msr " reg ", %0" ::"r"(value) : "memory")

#define asm_mrs(reg) \
    ({ \
        uint64_t _value; \
        asm volatile("mrs %0, " reg : "=r"(_value)); \
        _value; \
    })

#define asm_dsb(opt) asm volatile("dsb " opt::: "memory")
#define asm_isb()    asm volatile("isb" ::: "memory")

#define asm_wfi() asm volatile("wfi" ::: "memory")

#define asm_irq_disable() asm volatile("msr daifset, #3" ::: "memory")
#define asm_irq_enable()  asm volatile("msr daifclr, #3" ::: "memory")

#define asm_pan_set(state) asm volatile(".inst 0xd500409f | ((" #state ") << 8)" ::: "memory")
