// SPDX-License-Identifier: BSD-3-Clause

    .text

    .globl arch_enter_kernel
    .type arch_enter_kernel, @function
    .balign 16
arch_enter_kernel:
    msr daifset, #0xf

    adrp x2, loader_mair
    ldr x2, [x2, :lo12:loader_mair]
    adrp x3, loader_tcr
    ldr x3, [x3, :lo12:loader_tcr]

    // The firmware's TCR has to change too, so we switch with the MMU off.
    // This code is identity mapped in both the old and the new tables.
    mrs x4, sctlr_el1
    bic x5, x4, #(1 << 0)
    msr sctlr_el1, x5
    isb

    msr mair_el1, x2
    msr tcr_el1, x3
    msr ttbr0_el1, x0
    msr ttbr1_el1, x0
    isb
    tlbi vmalle1
    dsb nsh
    isb

    // Turn the MMU and caches on.
    bic x4, x4, #(1 << 1)
    bic x4, x4, #(1 << 19)
    bic x4, x4, #(3 << 24)
    orr x4, x4, #(1 << 0)
    orr x4, x4, #(1 << 2)
    orr x4, x4, #(1 << 12)
    msr sctlr_el1, x4
    isb
    ic iallu
    dsb nsh
    isb

    br x1
    .size arch_enter_kernel, . - arch_enter_kernel
