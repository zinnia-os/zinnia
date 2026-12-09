// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <stdint.h>

static inline struct sys_ret syscall6(
    uintptr_t num,
    uintptr_t a0,
    uintptr_t a1,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t a4,
    uintptr_t a5
) {
    register uintptr_t r10 asm("r10") = a3;
    register uintptr_t r8 asm("r8") = a4;
    register uintptr_t r9 asm("r9") = a5;
    uintptr_t value;
    uintptr_t error;
    asm volatile("syscall"
                 : "=a"(value), "=d"(error)
                 : "a"(num), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
                 : "rcx", "r11", "memory");
    return (struct sys_ret){value, error};
}
