// SPDX-License-Identifier: BSD-3-Clause

    .text

    .globl _start
    .type _start, @function
    .balign 4
_start:
    stp x29, x30, [sp, #-32]!
    mov x29, sp
    stp x19, x20, [sp, #16]

    mov x19, x0 // Image handle
    mov x20, x1 // System table

    // Clear .bss
    adrp x0, __bss_start
    add x0, x0, :lo12:__bss_start
    adrp x1, __bss_end
    add x1, x1, :lo12:__bss_end
1:
    cmp x0, x1
    b.hs 2f
    strb wzr, [x0], #1
    b 1b
2:

    // Self-relocate
    adrp x0, __image_base
    add x0, x0, :lo12:__image_base
    adrp x1, _DYNAMIC
    add x1, x1, :lo12:_DYNAMIC
    bl efistub_relocate
    cbnz x0, 3f

    mov x0, x19
    mov x1, x20
    bl efi_main

3:
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #32
    ret
    .size _start, . - _start
