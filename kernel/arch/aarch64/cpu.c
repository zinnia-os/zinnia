// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/asm.h>
#include <arch/aarch64/cpu.h>
#include <arch/aarch64/exception.h>
#include <arch/aarch64/timer.h>
#include <core/percpu.h>

void arch_percpu_bsp_init() {
    asm_msr("tpidr_el1", (uint64_t)&percpu_bsp);
    asm_msr("vbar_el1", (uint64_t)aarch64_vectors);
    asm_isb();
}

// This is a thing only on Apple Silicon.
// We need to turn off FIQs if the firmware left them on so we don't get bombarded as soon as we unmask interrupts.
static void apple_quiesce_fiqs() {
    constexpr uint64_t MIDR_IMPL_APPLE = 0x61;
    if (((asm_mrs("midr_el1") >> 24) & 0xFF) != MIDR_IMPL_APPLE)
        return;

    asm_msr("s3_1_c15_c0_0", asm_mrs("s3_1_c15_c0_0") & ~(0xFLU << 8));  // PMCR0: IMODE off, clear IACT
    asm_msr("s3_7_c15_c0_4", asm_mrs("s3_7_c15_c0_4") & ~(0x7LU << 16)); // UPMCR0: IMODE off
    asm_msr("s3_5_c15_c1_1", 1LU);                                       // IPI_SR: clear pending fast IPI
    asm_isb();
}

bool aarch64_has_pan = false;

[[__percpu]]
uint64_t aarch64_mpidr;

void arch_percpu_init() {
    apple_quiesce_fiqs();

    asm_msr("cpacr_el1", asm_mrs("cpacr_el1") | ARCH_CPACR_FPEN);
    asm_isb();

    const uint64_t mmfr1 = asm_mrs("id_aa64mmfr1_el1");
    aarch64_has_pan = ((mmfr1 >> 20) & 0b1111) >= 0b0001; // 1 and above means PAN is supported.

    if (aarch64_has_pan) {
        asm_msr("sctlr_el1", asm_mrs("sctlr_el1") & ~ARCH_SCTLR_SPAN);
        asm_isb();
        asm_pan_set(1);
    }
    aarch64_timer_init();

    *percpu_ref(aarch64_mpidr) = asm_mrs("mpidr_el1") & ARCH_MPIDR_AFF_MASK;
    percpu_bsp.online = true;
}
