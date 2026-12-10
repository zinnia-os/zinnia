// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/irq.h>
#include <core/percpu.h>

static inline void arch_sched_preempt_disable() {
    bool state = irq_set_state(false);
    percpu_get()->sched.preempt_level++;
    irq_set_state(state);
}

static inline bool arch_sched_preempt_enable() {
    bool state = irq_set_state(false);
    bool zero = --percpu_get()->sched.preempt_level == 0;
    irq_set_state(state);
    return zero;
}
