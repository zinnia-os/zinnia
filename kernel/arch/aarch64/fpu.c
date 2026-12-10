// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/cpu.h>
#include <core/compiler.h>
#include <stddef.h>

DEFINE_ASM_FUNC(
    aarch64_fpu_save,
    ".arch_extension fp\n"
    ".arch_extension simd\n"
    "add x2, x0, %c[v]\n"
    "stp q0, q1, [x2], %c[pair]\n"
    "stp q2, q3, [x2], %c[pair]\n"
    "stp q4, q5, [x2], %c[pair]\n"
    "stp q6, q7, [x2], %c[pair]\n"
    "stp q8, q9, [x2], %c[pair]\n"
    "stp q10, q11, [x2], %c[pair]\n"
    "stp q12, q13, [x2], %c[pair]\n"
    "stp q14, q15, [x2], %c[pair]\n"
    "stp q16, q17, [x2], %c[pair]\n"
    "stp q18, q19, [x2], %c[pair]\n"
    "stp q20, q21, [x2], %c[pair]\n"
    "stp q22, q23, [x2], %c[pair]\n"
    "stp q24, q25, [x2], %c[pair]\n"
    "stp q26, q27, [x2], %c[pair]\n"
    "stp q28, q29, [x2], %c[pair]\n"
    "stp q30, q31, [x2], %c[pair]\n"
    "mrs x1, fpsr\n"
    "str w1, [x0, %c[fpsr]]\n"
    "mrs x1, fpcr\n"
    "str w1, [x0, %c[fpcr]]\n"
    "ret\n",
    [v] "i"(offsetof(struct aarch64_fpu_state, v)),
    [pair] "i"(2 * sizeof(((struct aarch64_fpu_state*)nullptr)->v[0])),
    [fpsr] "i"(offsetof(struct aarch64_fpu_state, fpsr)),
    [fpcr] "i"(offsetof(struct aarch64_fpu_state, fpcr))
);

DEFINE_ASM_FUNC(
    aarch64_fpu_restore,
    ".arch_extension fp\n"
    ".arch_extension simd\n"
    "add x2, x0, %c[v]\n"
    "ldp q0, q1, [x2], %c[pair]\n"
    "ldp q2, q3, [x2], %c[pair]\n"
    "ldp q4, q5, [x2], %c[pair]\n"
    "ldp q6, q7, [x2], %c[pair]\n"
    "ldp q8, q9, [x2], %c[pair]\n"
    "ldp q10, q11, [x2], %c[pair]\n"
    "ldp q12, q13, [x2], %c[pair]\n"
    "ldp q14, q15, [x2], %c[pair]\n"
    "ldp q16, q17, [x2], %c[pair]\n"
    "ldp q18, q19, [x2], %c[pair]\n"
    "ldp q20, q21, [x2], %c[pair]\n"
    "ldp q22, q23, [x2], %c[pair]\n"
    "ldp q24, q25, [x2], %c[pair]\n"
    "ldp q26, q27, [x2], %c[pair]\n"
    "ldp q28, q29, [x2], %c[pair]\n"
    "ldp q30, q31, [x2], %c[pair]\n"
    "ldr w1, [x0, %c[fpsr]]\n"
    "msr fpsr, x1\n"
    "ldr w1, [x0, %c[fpcr]]\n"
    "msr fpcr, x1\n"
    "ret\n",
    [v] "i"(offsetof(struct aarch64_fpu_state, v)),
    [pair] "i"(2 * sizeof(((struct aarch64_fpu_state*)nullptr)->v[0])),
    [fpsr] "i"(offsetof(struct aarch64_fpu_state, fpsr)),
    [fpcr] "i"(offsetof(struct aarch64_fpu_state, fpcr))
);
