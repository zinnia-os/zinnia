// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/errno.h>
#include <core/tailq.h>
#include <proc/signal.h>
#include <sync/spin.h>
#include <stddef.h>
#include <stdint.h>

struct process;
struct ptimer;

struct ptimer_set {
    struct spinlock lock;
    tailq_head(struct ptimer) timers;
    size_t count;
    int next_id;
};

struct ptimer_event {
    bool notify;
    signal_t signo;
    uintptr_t value;
};

void ptimer_set_init(struct ptimer_set* set);
void ptimer_clear(struct process* proc);

errno_t ptimer_create(struct process* proc, bool realtime, const struct ptimer_event* event, int* out_id);
errno_t ptimer_delete(struct process* proc, int id);
errno_t ptimer_settime(
    struct process* proc,
    int id,
    bool absolute,
    uint64_t value,
    uint64_t interval,
    uint64_t* out_old_value,
    uint64_t* out_old_interval
);
errno_t ptimer_gettime(struct process* proc, int id, uint64_t* out_value, uint64_t* out_interval);
errno_t ptimer_getoverrun(struct process* proc, int id, int* out_overrun);
void ptimer_signal_taken(struct process* proc, int id);
