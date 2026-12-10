// SPDX-License-Identifier: BSD-3-License

#include <arch/aarch64/asm.h>
#include <arch/aarch64/cpu.h>
#include <arch/aarch64/exception.h>
#include <arch/aarch64/irq.h>
#include <core/assert.h>
#include <core/compiler.h>
#include <core/percpu.h>
#include <mem/alloc.h>
#include <proc/sched.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct task_frame {
    uint64_t x19, x20, x21, x22, x23, x24, x25, x26, x27, x28, x29, x30;
};

static_assert(sizeof(struct task_frame) % 16 == 0);

struct task* perform_switch(uint64_t* old_sp, uint64_t new_sp, struct task* prev);

DEFINE_ASM_FUNC(
    perform_switch,
    "sub sp, sp, %c[size]\n"
    "stp x19, x20, [sp, %c[x19]]\n"
    "stp x21, x22, [sp, %c[x21]]\n"
    "stp x23, x24, [sp, %c[x23]]\n"
    "stp x25, x26, [sp, %c[x25]]\n"
    "stp x27, x28, [sp, %c[x27]]\n"
    "stp x29, x30, [sp, %c[x29]]\n"
    "mov x9, sp\n"
    "str x9, [x0]\n"
    "mov sp, x1\n"
    "ldp x19, x20, [sp, %c[x19]]\n"
    "ldp x21, x22, [sp, %c[x21]]\n"
    "ldp x23, x24, [sp, %c[x23]]\n"
    "ldp x25, x26, [sp, %c[x25]]\n"
    "ldp x27, x28, [sp, %c[x27]]\n"
    "ldp x29, x30, [sp, %c[x29]]\n"
    "add sp, sp, %c[size]\n"
    "mov x0, x2\n"
    "ret\n",
    [size] "i"(sizeof(struct task_frame)),
    [x19] "i"(offsetof(struct task_frame, x19)),
    [x21] "i"(offsetof(struct task_frame, x21)),
    [x23] "i"(offsetof(struct task_frame, x23)),
    [x25] "i"(offsetof(struct task_frame, x25)),
    [x27] "i"(offsetof(struct task_frame, x27)),
    [x29] "i"(offsetof(struct task_frame, x29))
);

struct task* arch_sched_switch(struct task* from, struct task* to) {
    arch_task_context_t* from_ctx = &from->context;
    arch_task_context_t* to_ctx = &to->context;

    if (from_ctx->fpu) {
        aarch64_fpu_save(from_ctx->fpu);
        from_ctx->tpidr = asm_mrs("tpidr_el0");
    }

    if (to_ctx->fpu) {
        aarch64_fpu_restore(to_ctx->fpu);
        asm_msr("tpidr_el0", to_ctx->tpidr);
    }

    return perform_switch(&from_ctx->sp, to_ctx->sp, from);
}

void task_entry_thunk();

DEFINE_ASM_FUNC(
    task_entry_thunk,
    "mov x2, x0\n"
    "mov x0, x19\n"
    "mov x1, x20\n"
    "mov x30, xzr\n"
    "b %c[entry]\n",
    [entry] "S"(task_entry)
);

errno_t arch_task_init(arch_task_context_t* context, void* entry, uintptr_t arg0, uintptr_t stack_start, bool is_user) {
    assert((stack_start & 0xF) == 0, "Task stack is not 16-byte aligned!");

    struct task_frame* frame = (struct task_frame*)stack_start - 1;
    *frame = (struct task_frame){
        .x19 = (uint64_t)entry,
        .x20 = arg0,
        .x30 = (uint64_t)task_entry_thunk,
    };
    context->sp = (uint64_t)frame;

    if (is_user) {
        context->fpu = mem_alloc(sizeof(*context->fpu), 0);
        if (!context->fpu)
            return ENOMEM;
        context->tpidr = 0;
    }

    return 0;
}

void arch_task_fini(arch_task_context_t* context) {
    if (context->fpu == nullptr)
        return;

    mem_free(context->fpu, sizeof(*context->fpu));
    context->fpu = nullptr;
}

void arch_task_fork(arch_task_context_t* dst) {
    if (!dst->fpu)
        return;

    aarch64_fpu_save(dst->fpu);
    dst->tpidr = asm_mrs("tpidr_el0");
}

void arch_sched_kick(struct percpu* cpu) {
    if (cpu->online)
        aarch64_irq_send_ipi(cpu);
}

void arch_context_init_user(arch_context_t* ctx, uintptr_t ip, uintptr_t sp) {
    *ctx = (arch_context_t){
        .pc = ip,
        .sp = sp,
        .pstate = ARCH_PSTATE_EL0T,
    };
    asm_msr("tpidr_el0", (uint64_t)0);
}

void arch_sched_jump_to_context(arch_context_t* context) {
    arch_context_t* frame = (arch_context_t*)(percpu_get()->kernel_stack - sizeof(*frame));
    memmove(frame, context, sizeof(*frame));
    aarch64_exception_return(frame);
}

void arch_sched_jump_to_user(uintptr_t ip, uintptr_t sp, uintptr_t arg) {
    arch_context_t context;
    arch_context_init_user(&context, ip, sp);
    context.x0 = arg;
    arch_sched_jump_to_context(&context);
}
