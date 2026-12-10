// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/asm.h>
#include <core/clock.h>
#include <core/init.h>
#include <core/print.h>
#include <core/time.h>
#include <core/timer.h>
#include <stdint.h>

constexpr uint64_t CNTV_CTL_ENABLE = 1 << 0;
constexpr uint64_t CNTV_CTL_IMASK = 1 << 1;
constexpr uint64_t CNTV_CTL_ISTATUS = 1 << 2;
constexpr uint64_t CNTKCTL_EL0VCTEN = 1 << 1;
constexpr uint64_t NS_PER_SEC = 1'000'000'000;

static uint64_t counter_freq;
static uint64_t counter_base;

static uint64_t read_counter() {
    asm_isb();
    return asm_mrs("cntvct_el0");
}

static uint64_t counts_to_ns(uint64_t counts) {
    return (uint64_t)((__uint128_t)counts * NS_PER_SEC / counter_freq);
}

static uint64_t ns_to_counts(uint64_t ns) {
    return (uint64_t)((__uint128_t)ns * counter_freq / NS_PER_SEC);
}

static void generic_timer_reset(struct clock* clock) {
    counter_base = read_counter();
}

static uint64_t generic_timer_elapsed_ns(struct clock* clock) {
    return counts_to_ns(read_counter() - counter_base);
}

static struct clock generic_clock = {
    .name = "generic",
    .priority = 255,
    .reset = generic_timer_reset,
    .get_elapsed_ns = generic_timer_elapsed_ns,
};

void arch_timer_program(uint64_t deadline_ns) {
    const uint64_t now = clock_get_elapsed_ns();
    const uint64_t delta = MIN(deadline_ns > now ? deadline_ns - now : 0, NS_PER_SEC);
    asm_msr("cntv_cval_el0", read_counter() + MAX(ns_to_counts(delta), 1));
    asm_msr("cntv_ctl_el0", CNTV_CTL_ENABLE);
    asm_isb();
}

bool aarch64_timer_pending() {
    const uint64_t ctl = asm_mrs("cntv_ctl_el0");
    return (ctl & (CNTV_CTL_ENABLE | CNTV_CTL_IMASK | CNTV_CTL_ISTATUS)) == (CNTV_CTL_ENABLE | CNTV_CTL_ISTATUS);
}

void aarch64_timer_interrupt() {
    asm_msr("cntv_ctl_el0", CNTV_CTL_ENABLE | CNTV_CTL_IMASK);
    asm_isb();
    timer_interrupt();
}

void aarch64_timer_cpu_init() {
    // Allow EL0 to read the virtual counter, but not the physical one or the timers.
    asm_msr("cntkctl_el1", CNTKCTL_EL0VCTEN);
    asm_msr("cntv_ctl_el0", CNTV_CTL_IMASK);
    // We don't use the physical timer.
    asm_msr("cntp_ctl_el0", CNTV_CTL_IMASK);
    asm_isb();
}

[[__init]]
void aarch64_timer_init() {
    counter_freq = asm_mrs("cntfrq_el0");
    if (!counter_freq) {
        log_err("CNTFRQ_EL0 is not set by firmware, no clock available\n");
        return;
    }

    log("Counter frequency is %lu.%03lu MHz\n", counter_freq / 1'000'000, (counter_freq / 1000) % 1000);
    aarch64_timer_cpu_init();
    clock_switch(&generic_clock);
}
