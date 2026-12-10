// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/irq.h>
#include <arch/aarch64/timer.h>
#include <core/compiler.h>
#include <core/errno.h>
#include <core/irq.h>
#include <core/panic.h>
#include <core/print.h>
#include <proc/sched.h>
#include <bits/preempt.h>

static const struct aarch64_irq_root* irq_root;

void aarch64_irq_set_root(const struct aarch64_irq_root* root) {
    if (irq_root) {
        log_warn("irq: Ignoring interrupt controller \"%s\", already using \"%s\"\n", root->name, irq_root->name);
        return;
    }
    irq_root = root;
    log("irq: Using \"%s\" as the root interrupt controller\n", root->name);
}

void aarch64_irq_handler(arch_context_t* ctx) {
    if (!irq_root)
        panic("IRQ at %#lx without an interrupt controller\n", ctx->pc);

    struct percpu* cpu = percpu_get();
    sched_preempt_disable();
    irq_root->handle_irq(ctx);
    sched_preempt_enable();
}

void aarch64_fiq_handler(arch_context_t* ctx) {
    if (!aarch64_timer_pending())
        panic("Unhandled FIQ at %#lx\n", ctx->pc);

    struct percpu* cpu = percpu_get();
    arch_sched_preempt_disable();
    aarch64_timer_interrupt();
    if (arch_sched_preempt_enable() && (cpu->sched.need_resched || cpu->sched.owe_preempt))
        sched_reschedule(&cpu->sched);
}

void aarch64_irq_send_ipi(struct percpu* target) {
    if (irq_root && irq_root->send_ipi)
        irq_root->send_ipi(target);
}

errno_t arch_irq_alloc_msi(struct msi_line** out) {
    // TODO
    return ENOSYS;
}

errno_t arch_irq_get_gsi(uint32_t gsi, struct irq_line** out) {
    // TODO
    return ENOSYS;
}

bool arch_irq_isa_override(
    uint8_t isa_irq,
    uint32_t* out_gsi,
    enum irq_trigger_mode* out_trigger,
    enum irq_polarity* out_polarity
) {
    return false;
}
