// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <core/atomic.h>
#include <core/errno.h>
#include <core/irq.h>
#include <core/percpu.h>
#include <core/print.h>
#include <core/tailq.h>
#include <core/tunable.h>
#include <core/utils.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>
#include <mem/stack.h>
#include <mem/vma.h>
#include <proc/private.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <sync/mutex.h>
#include <sync/park.h>
#include <sync/spin.h>
#include <sync/turnstile.h>
#include <bits/preempt.h>
#include <stdcountof.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

void sched_to_user(uintptr_t info_ptr) {
    struct task_start_info* info = (struct task_start_info*)info_ptr;
    uintptr_t ip = info->ip;
    uintptr_t sp = info->sp;
    uintptr_t arg = info->arg;
    mem_free(info, sizeof(*info));
    arch_sched_jump_to_user(ip, sp, arg);
}

void sched_to_user_context(uintptr_t ctx) {
    arch_context_t context = *(arch_context_t*)ctx;
    mem_free((void*)ctx, sizeof(arch_context_t));
    arch_sched_jump_to_context(&context);
}

static struct spinlock task_cache_lock;
static tailq_head(struct task) task_cache = {nullptr, &task_cache.tqh_first};

static struct task* task_alloc() {
    spin_lock(&task_cache_lock);
    struct task* task = tailq_first(&task_cache);
    if (task)
        tailq_remove(&task_cache, task, next);
    spin_unlock(&task_cache_lock);

    if (task == nullptr)
        return mem_alloc(sizeof(struct task), 0);

    size_t keep_start = offsetof(struct task, on_cpu);
    size_t keep_end = keep_start + sizeof(task->on_cpu);
    memset(task, 0, keep_start);
    memset((char*)task + keep_end, 0, sizeof(struct task) - keep_end);
    return task;
}

static void task_release(struct task* task) {
    spin_lock(&task_cache_lock);
    tailq_insert_tail(&task_cache, task, next);
    spin_unlock(&task_cache_lock);
}

static void task_init_common(struct task* task, const char* name, struct process* proc) {
    task->process = proc;
    task->space = proc->space;
    process_ref(proc);
    if (task->space != &kernel_vma)
        vma_ref(task->space);
    spin_init(&task->lock);
    atomic_store(&task->lockp, &task->lock, ATOMIC_RELAXED);
    strncpy(task->name, name, sizeof(task->name));
    task->base_prio = process_priority(proc);
    task->time_slice = atomic_load(&sched_time_slice_ns, ATOMIC_RELAXED);
    task->penalty = 0;
    task->feedback_epoch = 0;
    atomic_store(&task->priority, task->base_prio, ATOMIC_RELAXED);
    tailq_init(&task->pi_lenders);
    process_attach_task(proc, task);
}

errno_t task_create_current(const char* name, struct process* proc, struct task** out) {
    struct task* task = task_alloc();
    if (task == nullptr)
        return ENOMEM;

    task->turnstile = turnstile_alloc();
    if (task->turnstile == nullptr) {
        task_release(task);
        return ENOMEM;
    }

    task_init_common(task, name, proc);
    *out = task;
    return 0;
}

_Atomic(uint64_t) sched_time_slice_ns = SCHED_DEFAULT_SLICE_NS;
_Atomic(uint64_t) sched_boost_interval_ns = SCHED_DEFAULT_BOOST_INTERVAL_NS;

TUNABLE("sched_time_slice_ns", &sched_time_slice_ns, 100'000, 1'000'000'000, nullptr);
TUNABLE("sched_boost_interval_ns", &sched_boost_interval_ns, 1'000'000, 60'000'000'000, nullptr);

static mutex_t task_sys_lock;

static errno_t task_tid_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u64(buf, ((struct task*)sys_node_priv(attr))->id);
}

static errno_t task_name_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct task* task = sys_node_priv(attr);
    // The name buffer isn't necessarily NUL-terminated when it's full.
    *out_len = MIN(*out_len, sizeof(task->name));
    return sys_put_string(buf, out_len, task->name);
}

static errno_t task_state_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    static const char* const names[] = {
        [TASK_STATE_RUNNING] = "running",
        [TASK_STATE_READY] = "ready",
        [TASK_STATE_BLOCKED] = "blocked",
        [TASK_STATE_DEAD] = "dead",
    };
    struct task* task = sys_node_priv(attr);
    // Idle tasks show up as idle instead of their actual state.
    const bool idle = task->last_rq && task->last_rq->idle_task == task;
    return sys_put_string(buf, out_len, idle ? "idle" : names[task->state]);
}

static errno_t task_priority_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u8(buf, atomic_load(&((struct task*)sys_node_priv(attr))->priority, ATOMIC_RELAXED));
}

// The arg is the offset of the time counter inside the task.
static errno_t task_time_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    const uint8_t* task = sys_node_priv(attr);
    return sys_put_u64(buf, atomic_load((const _Atomic(uint64_t)*)(task + sys_node_arg(attr)), ATOMIC_RELAXED));
}

static const struct sys_attr task_attrs[] = {
    SYS_ATTR("tid", uint64_t, 0444, task_tid_get),
    SYS_ATTR_STRING("name", TASK_NAME_MAX, 0444, task_name_get),
    SYS_ATTR_STRING("state", 16, 0444, task_state_get),
    SYS_ATTR("priority", uint8_t, 0444, task_priority_get),
    SYS_ATTR("utime", uint64_t, 0444, task_time_get, offsetof(struct task, utime_ns)),
    SYS_ATTR("stime", uint64_t, 0444, task_time_get, offsetof(struct task, stime_ns)),
};

static void task_sys_release(void* priv) {
    task_release(priv);
}

static errno_t task_sys_create(struct task* task, struct sys_node* dir) {
    char name[24];
    ksnprintf(name, sizeof(name), "%zu", task->id);
    errno_t status = sys_dir_create(dir, name, 0555, task, &task->sys);
    if (status) {
        log_warn("sched: Unable to create task node %zu (%i)\n", task->id, status);
        return status;
    }

    sys_node_set_release(task->sys, task_sys_release);
    status = sys_attrs_create(task->sys, task_attrs, countof(task_attrs), task);
    if (status)
        log_warn("sched: Unable to fill task node %zu (%i)\n", task->id, status);
    return 0;
}

constexpr size_t KERNEL_STACK_SIZE = 16 * 1024;

errno_t task_create(const char* name, struct process* proc, task_fn_t entry, uintptr_t arg0, struct task** out) {
    if (!out)
        return EINVAL;

    struct task* new_task = task_alloc();
    if (new_task == nullptr)
        return ENOMEM;

    static atomic_size_t last_tid = 0;
    new_task->id = atomic_fetch_add(&last_tid, 1, ATOMIC_ACQUIRE);
    new_task->turnstile = turnstile_alloc();
    if (new_task->turnstile == nullptr) {
        task_release(new_task);
        return ENOMEM;
    }

    // Allocate a kernel stack.
    errno_t s = stack_init(&new_task->kernel_stack, KERNEL_STACK_SIZE);
    if (s != 0) {
        turnstile_free(new_task->turnstile);
        task_release(new_task);
        return s;
    }
    new_task->user_stack = 0;

    // Initialize the arch-dependent parts.
    s = arch_task_init(&new_task->context, entry, arg0, kernel_stack_top(&new_task->kernel_stack), true);
    if (s != 0) {
        stack_destroy(&new_task->kernel_stack);
        turnstile_free(new_task->turnstile);
        task_release(new_task);
        return s;
    }

    task_init_common(new_task, name, proc);

    // task_sys_publish picks up the task later if the process has no directory yet.
    mutex_lock(&task_sys_lock);
    if (proc->tasks_sys)
        task_sys_create(new_task, proc->tasks_sys);
    mutex_unlock(&task_sys_lock);

    *out = new_task;
    return 0;
}

static struct task* next_unpublished(struct process* proc) {
    spin_lock(&proc->tasks_lock);
    struct task* task = tailq_first(&proc->tasks);
    // Skip tasks that already have a node, are dying, or aren't fully set up yet.
    while (task && (task->sys || task->state == TASK_STATE_DEAD || !task->kernel_stack.base))
        task = tailq_next(task, process_link);
    spin_unlock(&proc->tasks_lock);
    return task;
}

void task_sys_publish(struct process* proc, struct sys_node* dir) {
    mutex_lock(&task_sys_lock);
    struct sys_node* old = proc->tasks_sys;
    proc->tasks_sys = dir;

    // We can't allocate sysfs nodes under `tasks_lock` and take one task at a time.
    while (dir) {
        struct task* task = next_unpublished(proc);
        if (!task || task_sys_create(task, dir))
            break;
    }
    mutex_unlock(&task_sys_lock);

    // Passing a null directory is how a dying process detaches its tasks.
    if (old)
        sys_node_unref(old);
}

void task_destroy(struct task* task) {
    mutex_lock(&task_sys_lock);
    struct sys_node* node = task->sys;
    task->sys = nullptr;
    mutex_unlock(&task_sys_lock);

    assert(tailq_empty(&task->pi_lenders), "Task %zu exited while owning contended locks", task->id);
    turnstile_free(task->turnstile);
    arch_task_fini(&task->context);
    stack_destroy(&task->kernel_stack);
    process_detach_task(task->process, task);
    if (task->space != &kernel_vma)
        vma_unref(task->space);
    process_unref(task->process);
    // A published task stays alive until the last reader of its sysfs node is done.
    if (node)
        sys_node_remove(node);
    else
        task_release(task);
}

static struct spinlock task_reap_lock;
static tailq_head(struct task) task_reap_list = {nullptr, &task_reap_list.tqh_first};
static _Atomic(struct task*) task_reaper;

void task_reap(struct task* task) {
    spin_lock(&task_reap_lock);
    tailq_insert_tail(&task_reap_list, task, next);
    spin_unlock(&task_reap_lock);

    struct task* reaper = atomic_load(&task_reaper, ATOMIC_ACQUIRE);
    if (reaper)
        sched_wake(reaper);
}

static void task_reaper_fn(uintptr_t) {
    while (true) {
        spin_lock(&task_reap_lock);
        struct task* task = tailq_first(&task_reap_list);
        if (task)
            tailq_remove(&task_reap_list, task, next);
        spin_unlock(&task_reap_lock);

        if (task)
            task_destroy(task);
        else
            sched_block(&percpu_get()->sched);
    }
}

static void task_reaper_stage_init(struct boot_info*) {
    struct task* task;
    errno_t status = task_create("reaper", process_kernel(), task_reaper_fn, 0, &task);
    assert(status == 0, "Unable to create task reaper");
    sched_set_priority(task, SCHED_PRIO_WORK_HIGH);
    atomic_store(&task_reaper, task, ATOMIC_RELEASE);
    sched_add_task(&percpu_get()->sched, task);
}
INIT_TASK(task_reaper_stage, "lib.task_reaper", task_reaper_stage_init);
INIT_DEPENDS(task_reaper_stage, sched_stage);

void task_lock(struct task* task) {
    while (true) {
        struct spinlock* lock = atomic_load(&task->lockp, ATOMIC_ACQUIRE);
        spin_lock(lock);
        if (atomic_load(&task->lockp, ATOMIC_RELAXED) == lock)
            return;
        spin_unlock(lock);
    }
}

void task_unlock(struct task* task) {
    spin_unlock(atomic_load(&task->lockp, ATOMIC_RELAXED));
}

void sched_sleep_until(uint64_t deadline_ns) {
    const uint8_t key = 0;
    park_timeout(&key, nullptr, nullptr, nullptr, 0, &deadline_ns);
}

void sched_preempt_disable() {
    arch_sched_preempt_disable();
}

void sched_preempt_enable() {
    if (!arch_sched_preempt_enable())
        return;
    struct scheduler* sched = &percpu_get()->sched;
    if ((sched->owe_preempt || sched->need_resched) && percpu_ref(irq_data)->depth == 0 && irq_get_state() &&
        sched->current)
        sched_reschedule(sched);
}

constexpr uint64_t LOAD_SHIFT = 11;
constexpr uint64_t LOAD_FIXED_1 = 1 << LOAD_SHIFT;
constexpr uint64_t LOAD_INTERVAL_NS = 5'000'000'000;

// These are exp(-5s / 1min), exp(-5s / 5min) and exp(-5s / 15min) in fixed point.
static const uint64_t load_exp[3] = {1884, 2014, 2037};
static _Atomic(uint64_t) load_avg[3];
static struct timer load_timer;

static void load_tick(struct timer* timer) {
    const uint64_t active = (uint64_t)sched_nr_running() * LOAD_FIXED_1;
    for (size_t i = 0; i < countof(load_avg); i++) {
        const uint64_t old = atomic_load(&load_avg[i], ATOMIC_RELAXED);
        // Adding half a unit rounds instead of always truncating down.
        const uint64_t next =
            (old * load_exp[i] + active * (LOAD_FIXED_1 - load_exp[i]) + LOAD_FIXED_1 / 2) >> LOAD_SHIFT;
        atomic_store(&load_avg[i], next, ATOMIC_RELAXED);
    }
    timer_arm_after(timer, LOAD_INTERVAL_NS);
}

static errno_t loadavg_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    for (size_t i = 0; i < count; i++) {
        const uint32_t milli = (atomic_load(&load_avg[index + i], ATOMIC_RELAXED) * 1000) >> LOAD_SHIFT;
        memcpy((uint32_t*)buf + i, &milli, sizeof(milli));
    }
    *out_len = count * sizeof(uint32_t);
    return 0;
}

static const struct sys_attr loadavg_attr =
    SYS_ATTR_ARRAY("sched_loadavg", uint32_t, countof(load_avg), 0444, loadavg_get);

static errno_t cpu_time_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct scheduler* sched = sys_node_priv(attr);
    const enum sched_time which = sys_node_arg(attr);
    return sys_put_u64(buf, atomic_load(&sched->acct.time[which], ATOMIC_RELAXED));
}

static const struct sys_attr cpu_attrs[] = {
    SYS_ATTR("user", uint64_t, 0444, cpu_time_get, SCHED_TIME_USER),
    SYS_ATTR("system", uint64_t, 0444, cpu_time_get, SCHED_TIME_SYSTEM),
    SYS_ATTR("irq", uint64_t, 0444, cpu_time_get, SCHED_TIME_IRQ),
    SYS_ATTR("idle", uint64_t, 0444, cpu_time_get, SCHED_TIME_IDLE),
};

[[__init]]
static void sched_sysfs_init(struct boot_info*) {
    timer_init(&load_timer, load_tick);
    timer_arm_after(&load_timer, LOAD_INTERVAL_NS);

    errno_t status = sys_attr_create(sys_kernel_node(), &loadavg_attr, nullptr);
    if (status)
        log_warn("sched: Unable to create /sys/kernel/sched_loadavg (%i)\n", status);

    struct sys_node* cpus;
    // Every CPU gets a directory with its time counters.
    status = sys_subsystem_create("cpu", &cpus);
    for (size_t i = 0; !status && i < percpu_count(); i++) {
        char name[16];
        ksnprintf(name, sizeof(name), "%zu", i);
        struct sys_node* node;
        struct scheduler* sched = &percpu_cpu(i)->sched;
        status = sys_dir_create(cpus, name, 0555, sched, &node);
        if (!status)
            status = sys_attrs_create(node, cpu_attrs, countof(cpu_attrs), sched);
    }
    if (status)
        log_warn("sched: Unable to create /sys/cpu (%i)\n", status);
}
INIT_TASK(sched_sysfs_stage, "lib.sched.sysfs", sched_sysfs_init);
INIT_DEPENDS(sched_sysfs_stage, sysfs_stage);
INIT_DEPENDS(sched_sysfs_stage, sched_stage);
