// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <stdint.h>

constexpr uint64_t ARCH_SCTLR_SPAN = 1LU << 23;
constexpr uint64_t ARCH_CPACR_FPEN = 3LU << 20;
constexpr uint64_t ARCH_PSTATE_MODE_MASK = 0xF;
constexpr uint64_t ARCH_PSTATE_EL0T = 0x0;
constexpr uint64_t ARCH_PSTATE_I = 1LU << 7;
constexpr uint64_t ARCH_PSTATE_PAN = 1LU << 22;
constexpr uint64_t ARCH_PSTATE_NZCV = 0xFLU << 28;

constexpr uint64_t ARCH_ESR_EC_SHIFT = 26;
constexpr uint64_t ARCH_ESR_EC_MASK = 0x3F;
constexpr uint64_t ARCH_ESR_EC_UNKNOWN = 0x00;
constexpr uint64_t ARCH_ESR_EC_FP_ACCESS = 0x07;
constexpr uint64_t ARCH_ESR_EC_ILLEGAL_STATE = 0x0E;
constexpr uint64_t ARCH_ESR_EC_SVC64 = 0x15;
constexpr uint64_t ARCH_ESR_EC_SYSREG = 0x18;
constexpr uint64_t ARCH_ESR_EC_IABT_LOW = 0x20;
constexpr uint64_t ARCH_ESR_EC_IABT_CUR = 0x21;
constexpr uint64_t ARCH_ESR_EC_PC_ALIGN = 0x22;
constexpr uint64_t ARCH_ESR_EC_DABT_LOW = 0x24;
constexpr uint64_t ARCH_ESR_EC_DABT_CUR = 0x25;
constexpr uint64_t ARCH_ESR_EC_SP_ALIGN = 0x26;
constexpr uint64_t ARCH_ESR_EC_FP_EXC64 = 0x2C;
constexpr uint64_t ARCH_ESR_EC_SOFTSTEP_LOW = 0x32;
constexpr uint64_t ARCH_ESR_EC_BRK64 = 0x3C;
constexpr uint64_t ARCH_ESR_DABT_WNR = 1LU << 6;
constexpr uint64_t ARCH_ESR_DFSC_MASK = 0x3C;
constexpr uint64_t ARCH_ESR_DFSC_PERMISSION = 0x0C;

struct aarch64_fpu_state {
    __uint128_t v[32];
    uint32_t fpsr;
    uint32_t fpcr;
};

extern bool aarch64_has_pan;

// MPIDR_EL1 Aff3, Aff2, Aff1, Aff0
constexpr uint64_t ARCH_MPIDR_AFF_MASK = 0xFF'00FF'FFFF;

// Per-CPU MPIDR.
extern uint64_t aarch64_mpidr;

void aarch64_cpu_setup();
void aarch64_smp_init();
void aarch64_fpu_save(struct aarch64_fpu_state* state);
void aarch64_fpu_restore(const struct aarch64_fpu_state* state);
