// SPDX-License-Identifier: BSD-3-Clause

#include <core/compiler.h>

DEFINE_ASM_FUNC_SECTION(
    _start,
    ".init.text",
    "lea rsp, [rip + __ld_stack_top]\n"
    "push 0\n" // Stop unwinding here.
    "jmp kernel_entry\n"
);
