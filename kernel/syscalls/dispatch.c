// SPDX-License-Identifier: BSD-3-Clause

#include <core/compiler.h>
#include <core/errno.h>
#include <core/irq.h>
#include <core/panic.h>
#include <core/percpu.h>
#include <core/types.h>
#include <core/utils.h>
#include <proc/sched.h>
#include <proc/signal.h>
#include <syscalls/syscall.h>
#include <bits/signal.h>
#include <stdcountof.h>

// Declare all syscalls.
#define SYSCALL_DECLARE(name, num_args) extern void sys_##name(...);
#include <syscalls/syscall_list.inc>
#undef SYSCALL_DECLARE

// Define all syscalls.
const struct syscall syscall_table[256] = {
#define SYSCALL_DECLARE(name, num_args) [__NR_##name] = {sys_##name, num_args},
#include <syscalls/syscall_list.inc>
#undef SYSCALL_DECLARE
};

static void syscall_do_signals(arch_context_t* ctx, const arch_syscall_restart_t* restart, errno_t error) {
    struct task* task = percpu_get()->sched.current;
    const bool restarting = error == ERESTART;
    if (restarting || signal_pending(task) || task->signals.restore_mask)
        signal_deliver(ctx, restarting ? restart : nullptr);
}

void syscall_dispatch(arch_context_t* ctx) {
    const size_t num = ctx->ARCH_CTX_NUM;
    arch_syscall_restart_t restart;
    syscall_save(ctx, &restart);
    irq_set_state(true);

    if (__unlikely(num >= countof(syscall_table) || syscall_table[num].func == nullptr)) {
        ctx->ARCH_CTX_RET1 = ENOSYS;
        syscall_do_signals(ctx, &restart, ENOSYS);
        irq_set_state(false);
        return;
    }

    struct syscall_ret ret;
    void* syscall_func = syscall_table[num].func;
    switch (syscall_table[num].num_args) {
    case -1: {
        struct syscall_ret (*func)(arch_context_t*) = syscall_func;
        ret = func(ctx);
        break;
    }
    case 0: {
        struct syscall_ret (*func)() = syscall_func;
        ret = func();
        break;
    }
    case 1: {
        struct syscall_ret (*func)(uintptr_t) = syscall_func;
        ret = func(ctx->ARCH_CTX_A0);
        break;
    }
    case 2: {
        struct syscall_ret (*func)(uintptr_t, uintptr_t) = syscall_func;
        ret = func(ctx->ARCH_CTX_A0, ctx->ARCH_CTX_A1);
        break;
    }
    case 3: {
        struct syscall_ret (*func)(uintptr_t, uintptr_t, uintptr_t) = syscall_func;
        ret = func(ctx->ARCH_CTX_A0, ctx->ARCH_CTX_A1, ctx->ARCH_CTX_A2);
        break;
    }
    case 4: {
        struct syscall_ret (*func)(uintptr_t, uintptr_t, uintptr_t, uintptr_t) = syscall_func;
        ret = func(ctx->ARCH_CTX_A0, ctx->ARCH_CTX_A1, ctx->ARCH_CTX_A2, ctx->ARCH_CTX_A3);
        break;
    }
    case 5: {
        struct syscall_ret (*func)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t) = syscall_func;
        ret = func(ctx->ARCH_CTX_A0, ctx->ARCH_CTX_A1, ctx->ARCH_CTX_A2, ctx->ARCH_CTX_A3, ctx->ARCH_CTX_A4);
        break;
    }
    case 6: {
        struct syscall_ret (*func)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t) = syscall_func;
        ret = func(
            ctx->ARCH_CTX_A0,
            ctx->ARCH_CTX_A1,
            ctx->ARCH_CTX_A2,
            ctx->ARCH_CTX_A3,
            ctx->ARCH_CTX_A4,
            ctx->ARCH_CTX_A5
        );
        break;
    }
    default:
        panic("Syscall %zu has more than 6 arguments\n", num);
    }

    ctx->ARCH_CTX_RET0 = ret.value;
    ctx->ARCH_CTX_RET1 = ret.error;
    syscall_do_signals(ctx, &restart, ret.error);
    irq_set_state(false);
}
