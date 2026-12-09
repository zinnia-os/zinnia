// SPDX-License-Identifier: BSD-3-Clause

.text

.globl _start
.type _start, @function
_start:
    li fp, 0
    li ra, 0
    mv a0, sp
    andi sp, sp, -16
    call main
    li a7, 0
    ecall
    unimp
.size _start, . - _start

.section .note.GNU-stack, "", @progbits
