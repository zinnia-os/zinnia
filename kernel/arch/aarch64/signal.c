// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/asm.h>
#include <arch/aarch64/cpu.h>
#include <core/errno.h>
#include <core/utils.h>
#include <mem/layout.h>
#include <mem/usercopy.h>
#include <proc/signal.h>
#include <stddef.h>
#include <string.h>
#include <zinnia/signal.h>
#include <zinnia/ucontext.h>

static_assert(sizeof(((__mcontext_t*)0)->mc_x) == offsetof(arch_context_t, sp));

size_t arch_signal_frame_size() {
    return ROUND_UP(sizeof(struct __siginfo), 16) + sizeof(__ucontext_t) + 16;
}

errno_t arch_signal_setup_frame(arch_context_t* ctx, const struct sig_delivery* delivery) {
    if (!mem_addr_is_user(delivery->handler) || !mem_addr_is_user(delivery->restorer))
        return EFAULT;

    // Check if the interrupted code was already running on the alternate stack.
    const bool on_alt =
        delivery->alt_size && ctx->sp > delivery->alt_sp && ctx->sp - delivery->alt_sp <= delivery->alt_size;
    const bool use_alt = (delivery->flags & __SA_ONSTACK) && delivery->alt_size && !on_alt;
    const uint64_t base = use_alt ? delivery->alt_sp + delivery->alt_size : ctx->sp;
    if (base < arch_signal_frame_size() || !mem_addr_is_user(base - 1))
        return EFAULT;

    const uint64_t info_addr = ROUND_DOWN(base - sizeof(struct __siginfo), 16);
    const uint64_t uc_addr = ROUND_DOWN(info_addr - sizeof(__ucontext_t), 16);
    if ((use_alt || on_alt) && uc_addr < delivery->alt_sp)
        return EFAULT;

    struct aarch64_fpu_state fpu;
    aarch64_fpu_save(&fpu);

    const bool is_fault = delivery->sig == SIGSEGV || delivery->sig == SIGBUS;

    __ucontext_t uc = {
        .uc_flags = __UC_SIGMASK | __UC_STACK | __UC_CPU | __UC_TLSBASE,
        .uc_sigmask = delivery->old_mask,
        .uc_stack =
            {
                .ss_sp = (__user void*)delivery->alt_sp,
                .ss_size = delivery->alt_size,
                .ss_flags = on_alt       ? __SS_ONSTACK
                    : delivery->alt_size ? 0
                                         : __SS_DISABLE,
            },
        .uc_mcontext = {
            .mc_sp = ctx->sp,
            .mc_pc = ctx->pc,
            .mc_pstate = ctx->pstate,
            .mc_tpidr = asm_mrs("tpidr_el0"),
            .mc_far = is_fault ? (uint64_t)delivery->info.si_addr : 0,
            .mc_fpregs = {
                .fpsr = fpu.fpsr,
                .fpcr = fpu.fpcr,
            },
        },
    };

    memcpy(uc.uc_mcontext.mc_x, &ctx->x0, sizeof(uc.uc_mcontext.mc_x));
    memcpy(uc.uc_mcontext.mc_fpregs.vregs, fpu.v, sizeof(fpu.v));

    const bool ok = usercopy_write((__user void*)info_addr, &delivery->info, sizeof(delivery->info)) &&
        usercopy_write((__user void*)uc_addr, &uc, sizeof(uc));
    if (!ok)
        return EFAULT;

    ctx->pc = delivery->handler;
    ctx->x0 = delivery->sig;
    ctx->x1 = info_addr;
    ctx->x2 = uc_addr;
    ctx->x30 = delivery->restorer;
    ctx->sp = uc_addr;

    return 0;
}

errno_t arch_signal_restore_context(arch_context_t* ctx, const __ucontext_t* uc, uintptr_t uc_addr) {
    const __mcontext_t* mc = &uc->uc_mcontext;

    if (uc->uc_flags & __UC_CPU) {
        if (!mem_addr_is_user(mc->mc_pc) || !mem_addr_is_user(mc->mc_pc))
            return EFAULT;

        memcpy(&ctx->x0, mc->mc_x, sizeof(mc->mc_x)); // Copy gpregs
        ctx->sp = mc->mc_sp;
        ctx->pc = mc->mc_pc;
        ctx->pstate = (mc->mc_pstate & ARCH_PSTATE_NZCV) | ARCH_PSTATE_EL0T;
    }

    if (uc->uc_flags & __UC_TLSBASE)
        asm_msr("tpidr_el0", mc->mc_tpidr);

    struct aarch64_fpu_state fpu = {.fpsr = mc->mc_fpregs.fpsr, .fpcr = mc->mc_fpregs.fpcr};
    memcpy(fpu.v, mc->mc_fpregs.vregs, sizeof(fpu.v)); // Copy fpregs
    aarch64_fpu_restore(&fpu);

    return 0;
}

void arch_syscall_save(const arch_context_t* ctx, arch_syscall_restart_t* out) {
    out->x0 = ctx->x0;
    out->x1 = ctx->x1;
}

void arch_syscall_restart(arch_context_t* ctx, const arch_syscall_restart_t* restart) {
    ctx->pc -= 4;
    ctx->x0 = restart->x0;
    ctx->x1 = restart->x1;
}

void arch_syscall_set_return(arch_context_t* ctx, uintptr_t value, errno_t error) {
    ctx->x0 = value;
    ctx->x1 = error;
}

bool arch_context_is_user(const arch_context_t* ctx) {
    return (ctx->pstate & ARCH_PSTATE_MODE_MASK) == ARCH_PSTATE_EL0T;
}
