// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/asm.h>
#include <arch/aarch64/cpu.h>
#include <arch/aarch64/exception.h>
#include <arch/aarch64/irq.h>
#include <core/compiler.h>
#include <core/irq.h>
#include <core/panic.h>
#include <mem/vma.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <syscalls/syscall.h>
#include <stddef.h>

static_assert(offsetof(arch_context_t, x0) == 0);
static_assert(offsetof(arch_context_t, x30) == 30 * sizeof(uint64_t));

constexpr size_t FRAME_SIZE = ROUND_UP(sizeof(arch_context_t), 16);

static signal_t exception_signal(uint64_t ec, int* code) {
    *code = __SI_KERNEL;
    switch (ec) {
    case ARCH_ESR_EC_UNKNOWN:
    case ARCH_ESR_EC_ILLEGAL_STATE:
    case ARCH_ESR_EC_SYSREG:
        *code = __ILL_ILLOPC;
        return SIGILL;
    case ARCH_ESR_EC_BRK64:
    case ARCH_ESR_EC_SOFTSTEP_LOW:
        *code = __TRAP_BRKPT;
        return SIGTRAP;
    case ARCH_ESR_EC_PC_ALIGN:
    case ARCH_ESR_EC_SP_ALIGN:
        *code = __BUS_ADRALN;
        return SIGBUS;
    case ARCH_ESR_EC_FP_EXC64:
        return SIGFPE;
    default:
        return 0;
    }
}

static void handle_abort(arch_context_t* ctx, uint64_t esr, uint64_t far, bool from_user, bool fetch) {
    const uint64_t dfsc = esr & ARCH_ESR_DFSC_MASK;
    const struct vma_fault_info info = {
        .ip = ctx->pc,
        .addr = far,
        .caused_by_user = from_user,
        .caused_by_write = !fetch && (esr & ARCH_ESR_DABT_WNR),
        .caused_by_fetch = fetch,
        .page_was_present = dfsc == ARCH_ESR_DFSC_PERMISSION,
    };

    struct task* current = percpu_get()->sched.current;
    const bool irqs_were_on = !(ctx->pstate & ARCH_PSTATE_I);
    if (irqs_were_on)
        irq_set_state(true);

    const errno_t fault_status = current && current->space ? vma_page_fault(current->space, &info) : EFAULT;

    if (irqs_were_on)
        irq_set_state(false);

    if (!fault_status)
        return;

    if (current && current->usercopy_region) {
        struct usercopy_region* region = current->usercopy_region;
        if (ctx->pc >= (uintptr_t)region->start_ip && ctx->pc < (uintptr_t)region->end_ip) {
            ctx->pc = (uintptr_t)region->fault_ip;
            return;
        }
    }

    if (from_user) {
        const struct sig_info fault = {
            .code = fault_status == EACCES ? __SEGV_ACCERR : __SEGV_MAPERR,
            .addr = info.addr,
        };
        signal_force(current, SIGSEGV, &fault);
        return;
    }

    panic(
        "Unrecoverable page fault. Attempted to %s a %s page at %#lx (IP: %#lx)\n",
        info.caused_by_write       ? "write to"
            : info.caused_by_fetch ? "execute on"
                                   : "read from",
        info.page_was_present ? "present" : "non-present",
        info.addr,
        info.ip
    );
}

static void deliver_to_user(arch_context_t* ctx) {
    struct task* task = percpu_get()->sched.current;
    if (!task || task->process == process_kernel() || !signal_pending(task))
        return;
    irq_set_state(true);
    signal_deliver(ctx, nullptr);
    irq_set_state(false);
}

void aarch64_exception_handler(arch_context_t* ctx, uint64_t kind) {
    const uint64_t esr = asm_mrs("esr_el1");
    const uint64_t far = asm_mrs("far_el1");
    const uint64_t ec = (esr >> ARCH_ESR_EC_SHIFT) & ARCH_ESR_EC_MASK;
    const bool from_user = arch_context_is_user(ctx);

    switch (kind % 4) {
    case 0:
        break;
    case 1:
        aarch64_irq_handler(ctx);
        goto done;
    case 2:
        aarch64_fiq_handler(ctx);
        goto done;
    default:
        panic("SError at %#lx, esr: %#lx\n", ctx->pc, esr);
    }

    switch (ec) {
    case ARCH_ESR_EC_SVC64:
        if (!from_user)
            break;
        syscall_dispatch(ctx);
        return;
    case ARCH_ESR_EC_DABT_LOW:
    case ARCH_ESR_EC_DABT_CUR:
        handle_abort(ctx, esr, far, from_user, false);
        goto done;
    case ARCH_ESR_EC_IABT_LOW:
    case ARCH_ESR_EC_IABT_CUR:
        handle_abort(ctx, esr, far, from_user, true);
        goto done;
    default:
        break;
    }

    if (from_user) {
        int code;
        const signal_t sig = exception_signal(ec, &code);
        if (sig) {
            const struct sig_info fault = {.code = code, .addr = ctx->pc};
            signal_force(percpu_get()->sched.current, sig, &fault);
            goto done;
        }
    }

    panic("Unhandled exception %lu at %#lx, esr: %#lx, far: %#lx\n", kind, ctx->pc, esr, far);

done:
    if (from_user)
        deliver_to_user(ctx);
}

#define IRP_GPRS_ALL \
    "0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, " \
    "29, 30\n"

#define IRP_GPRS_NO_X0_X1 \
    "2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30\n"

DEFINE_ASM_FUNC(
    aarch64_exception_return,
    "mov sp, x0\n"
    "ldr x2, [sp, %c[pc]]\n"
    "ldr x3, [sp, %c[pstate]]\n"
    "msr elr_el1, x2\n"
    "msr spsr_el1, x3\n"
    "tst x3, %c[mode]\n"
    "b.ne 1f\n"
    "ldr x4, [sp, %c[sp]]\n"
    "msr sp_el0, x4\n"
    "1:\n"
    ".irp n, " IRP_GPRS_NO_X0_X1
    "ldr x\\n, [sp, \\n * 8]\n"
    ".endr\n"
    "ldp x0, x1, [sp]\n"
    "add sp, sp, %c[size]\n"
    "eret\n",
    [sp] "i"(offsetof(arch_context_t, sp)),
    [pc] "i"(offsetof(arch_context_t, pc)),
    [pstate] "i"(offsetof(arch_context_t, pstate)),
    [mode] "i"(ARCH_PSTATE_MODE_MASK),
    [size] "i"(FRAME_SIZE)
);

void exception_entry();

DEFINE_ASM_FUNC(
    exception_entry,
    ".irp n, " IRP_GPRS_NO_X0_X1
    "str x\\n, [sp, \\n * 8]\n"
    ".endr\n"
    "mrs x2, elr_el1\n"
    "mrs x3, spsr_el1\n"
    "str x2, [sp, %c[pc]]\n"
    "str x3, [sp, %c[pstate]]\n"
    "add x4, sp, %c[size]\n"
    "tst x3, %c[mode]\n"
    "b.ne 1f\n"
    "mrs x4, sp_el0\n"
    "mov x29, xzr\n"
    "1:\n"
    "str x4, [sp, %c[sp]]\n"
    ".cfi_signal_frame\n"
    ".cfi_return_column 32\n"
    ".cfi_def_cfa sp, %c[size]\n"
    ".irp n, " IRP_GPRS_ALL
    ".cfi_offset x\\n, \\n * 8 - %c[size]\n"
    ".endr\n"
    ".cfi_offset 31, %c[sp] - %c[size]\n"
    ".cfi_offset 32, %c[pc] - %c[size]\n"
    "mov x0, sp\n"
    "bl %c[handler]\n"
    "mov x0, sp\n"
    "b %c[ret]\n",
    [sp] "i"(offsetof(arch_context_t, sp)),
    [pc] "i"(offsetof(arch_context_t, pc)),
    [pstate] "i"(offsetof(arch_context_t, pstate)),
    [mode] "i"(ARCH_PSTATE_MODE_MASK),
    [size] "i"(FRAME_SIZE),
    [handler] "S"(aarch64_exception_handler),
    [ret] "S"(aarch64_exception_return)
);

DEFINE_ASM(
    ".text.aarch64_vectors",
    "ax",
    ".balign 0x800\n"
    ".global aarch64_vectors\n"
    ".type aarch64_vectors, @function\n"
    "aarch64_vectors:\n"
    ".irp kind, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15\n"
    ".balign 0x80\n"
    "sub sp, sp, %c[size]\n"
    "stp x0, x1, [sp, %c[x0]]\n"
    "mov x1, \\kind\n"
    "b %c[entry]\n"
    ".endr\n"
    ".size aarch64_vectors, . - aarch64_vectors\n",
    [size] "i"(FRAME_SIZE),
    [x0] "i"(offsetof(arch_context_t, x0)),
    [entry] "S"(exception_entry)
);
