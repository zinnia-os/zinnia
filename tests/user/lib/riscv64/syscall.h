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
    register uintptr_t r_a0 asm("a0") = a0;
    register uintptr_t r_a1 asm("a1") = a1;
    register uintptr_t r_a2 asm("a2") = a2;
    register uintptr_t r_a3 asm("a3") = a3;
    register uintptr_t r_a4 asm("a4") = a4;
    register uintptr_t r_a5 asm("a5") = a5;
    register uintptr_t r_a7 asm("a7") = num;
    asm volatile("ecall" : "+r"(r_a0), "+r"(r_a1) : "r"(r_a2), "r"(r_a3), "r"(r_a4), "r"(r_a5), "r"(r_a7) : "memory");
    return (struct sys_ret){r_a0, r_a1};
}
