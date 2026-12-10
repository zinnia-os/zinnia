// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/percpu.h>
#include <bits/sched.h>

struct aarch64_irq_root {
    const char* name;
    void (*handle_irq)(arch_context_t* ctx);
    bool (*handle_fiq)(arch_context_t* ctx);
    void (*cpu_init)();
    void (*send_ipi)(struct percpu* target);
};

void aarch64_irq_set_root(const struct aarch64_irq_root* root);
void aarch64_irq_cpu_init();
void aarch64_irq_send_ipi(struct percpu* target);

void aarch64_irq_handler(arch_context_t* ctx);
void aarch64_fiq_handler(arch_context_t* ctx);
