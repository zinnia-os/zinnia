// SPDX-License-Identifier: BSD-3-Clause

#include <core/clock.h>
#include <core/timer.h>
#include <core/tunable.h>
#include <core/utils.h>
#include <mem/alloc.h>
#include <proc/process.h>
#include <proc/ptimer.h>
#include <proc/signal.h>
#include <stdckdint.h>

static _Atomic(uint64_t) ptimer_max = 1024;

TUNABLE("ptimer_max", &ptimer_max, 1, 65536, nullptr);

struct ptimer {
    tailq_link(struct ptimer) link;
    struct timer timer;
    struct process* proc;
    int id;
    bool realtime;
    bool notify;
    signal_t signo;
    uintptr_t value;
    uint64_t deadline;
    uint64_t interval;
    int overrun;
    int pending_overrun;
};

static struct ptimer* find_locked(struct ptimer_set* set, int id) {
    for (struct ptimer* pt = tailq_first(&set->timers); pt; pt = tailq_next(pt, link)) {
        if (pt->id == id)
            return pt;
    }
    return nullptr;
}

static int saturate(uint64_t value) {
    return value > INT32_MAX ? INT32_MAX : (int)value;
}

static uint64_t add_saturating(uint64_t a, uint64_t b) {
    uint64_t sum;
    return ckd_add(&sum, a, b) ? UINT64_MAX : sum;
}

static void ptimer_fn(struct timer* timer) {
    struct ptimer* pt = containerof(timer, struct ptimer, timer);
    struct ptimer_set* set = &pt->proc->ptimers;
    const uint64_t now = clock_get_elapsed_ns();

    spin_lock(&set->lock);
    if (!pt->deadline || pt->deadline > now) {
        spin_unlock(&set->lock);
        return;
    }

    uint64_t count = 1;
    if (pt->interval) {
        const uint64_t missed = (now - pt->deadline) / pt->interval;
        count += missed;
        uint64_t next;
        if (ckd_mul(&next, missed + 1, pt->interval) || ckd_add(&next, next, pt->deadline)) {
            pt->deadline = 0;
        } else {
            pt->deadline = next;
            timer_arm(&pt->timer, next);
        }
    } else {
        pt->deadline = 0;
    }
    const bool notify = pt->notify;
    const int signo = pt->signo;
    const struct sig_info info = {.code = __SI_TIMER, .value = pt->value, .timer_id = pt->id};
    spin_unlock(&set->lock);

    if (!notify)
        return;
    const bool sent = signal_send_timer(pt->proc, signo, &info);

    spin_lock(&set->lock);
    if (sent)
        pt->pending_overrun = saturate(count - 1);
    else
        pt->pending_overrun = saturate(add_saturating(pt->pending_overrun, count));
    spin_unlock(&set->lock);
}

void ptimer_set_init(struct ptimer_set* set) {
    spin_init(&set->lock);
    tailq_init(&set->timers);
    set->count = 0;
    set->next_id = 0;
}

void ptimer_clear(struct process* proc) {
    struct ptimer_set* set = &proc->ptimers;
    spin_lock(&set->lock);
    struct ptimer* pt = tailq_first(&set->timers);
    for (struct ptimer* it = pt; it; it = tailq_next(it, link))
        it->deadline = 0;
    tailq_init(&set->timers);
    set->count = 0;
    spin_unlock(&set->lock);

    while (pt) {
        struct ptimer* next = tailq_next(pt, link);
        timer_cancel(&pt->timer);
        mem_free(pt, sizeof(*pt));
        pt = next;
    }
}

errno_t ptimer_create(struct process* proc, bool realtime, const struct ptimer_event* event, int* out_id) {
    struct ptimer* pt = mem_alloc(sizeof(*pt), 0);
    if (!pt)
        return ENOMEM;
    timer_init(&pt->timer, ptimer_fn);
    pt->proc = proc;
    pt->realtime = realtime;

    struct ptimer_set* set = &proc->ptimers;
    spin_lock(&set->lock);
    if (set->count >= atomic_load(&ptimer_max, ATOMIC_RELAXED) || set->next_id == INT32_MAX) {
        spin_unlock(&set->lock);
        mem_free(pt, sizeof(*pt));
        return EAGAIN;
    }
    pt->id = ++set->next_id;
    if (event) {
        pt->notify = event->notify;
        pt->signo = event->signo;
        pt->value = event->value;
    } else {
        pt->notify = true;
        pt->signo = SIGALRM;
        pt->value = pt->id;
    }
    tailq_insert_tail(&set->timers, pt, link);
    set->count++;
    spin_unlock(&set->lock);

    *out_id = pt->id;
    return 0;
}

errno_t ptimer_delete(struct process* proc, int id) {
    struct ptimer_set* set = &proc->ptimers;
    spin_lock(&set->lock);
    struct ptimer* pt = find_locked(set, id);
    if (!pt) {
        spin_unlock(&set->lock);
        return EINVAL;
    }
    tailq_remove(&set->timers, pt, link);
    set->count--;
    pt->deadline = 0;
    spin_unlock(&set->lock);

    timer_cancel(&pt->timer);
    mem_free(pt, sizeof(*pt));
    return 0;
}

static uint64_t remaining_locked(struct ptimer* pt, uint64_t now) {
    if (!pt->deadline)
        return 0;
    return pt->deadline > now ? pt->deadline - now : 1;
}

static uint64_t to_deadline(struct ptimer* pt, bool absolute, uint64_t value, uint64_t now) {
    if (!absolute)
        return add_saturating(now, value);
    if (!pt->realtime)
        return MAX(value, 1);

    const uint64_t wall = clock_get_realtime_ns();
    return value <= wall ? MAX(now, 1) : add_saturating(now, value - wall);
}

errno_t ptimer_settime(
    struct process* proc,
    int id,
    bool absolute,
    uint64_t value,
    uint64_t interval,
    uint64_t* out_old_value,
    uint64_t* out_old_interval
) {
    struct ptimer_set* set = &proc->ptimers;
    const uint64_t now = clock_get_elapsed_ns();

    spin_lock(&set->lock);
    struct ptimer* pt = find_locked(set, id);
    if (!pt) {
        spin_unlock(&set->lock);
        return EINVAL;
    }

    *out_old_value = remaining_locked(pt, now);
    *out_old_interval = pt->interval;

    pt->interval = interval;
    pt->deadline = value ? to_deadline(pt, absolute, value, now) : 0;
    if (pt->deadline)
        timer_arm(&pt->timer, pt->deadline);
    spin_unlock(&set->lock);
    return 0;
}

errno_t ptimer_gettime(struct process* proc, int id, uint64_t* out_value, uint64_t* out_interval) {
    struct ptimer_set* set = &proc->ptimers;
    const uint64_t now = clock_get_elapsed_ns();

    spin_lock(&set->lock);
    struct ptimer* pt = find_locked(set, id);
    if (pt) {
        *out_value = remaining_locked(pt, now);
        *out_interval = pt->interval;
    }
    spin_unlock(&set->lock);
    return pt ? 0 : EINVAL;
}

errno_t ptimer_getoverrun(struct process* proc, int id, int* out_overrun) {
    struct ptimer_set* set = &proc->ptimers;
    spin_lock(&set->lock);
    struct ptimer* pt = find_locked(set, id);
    if (pt)
        *out_overrun = pt->overrun;
    spin_unlock(&set->lock);
    return pt ? 0 : EINVAL;
}

void ptimer_signal_taken(struct process* proc, int id) {
    struct ptimer_set* set = &proc->ptimers;
    spin_lock(&set->lock);
    struct ptimer* pt = find_locked(set, id);
    if (pt) {
        pt->overrun = pt->pending_overrun;
        pt->pending_overrun = 0;
    }
    spin_unlock(&set->lock);
}
