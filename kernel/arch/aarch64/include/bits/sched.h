// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/errno.h>
#include <bits/types.h>
#include <stdint.h>

struct aarch64_fpu_state;

struct arch_task_context {
    uint64_t sp;
    uint64_t tpidr;
    struct aarch64_fpu_state* fpu;
};
typedef struct arch_task_context arch_task_context_t;

struct arch_context {
    uint64_t x0;
    uint64_t x1;
    uint64_t x2;
    uint64_t x3;
    uint64_t x4;
    uint64_t x5;
    uint64_t x6;
    uint64_t x7;
    uint64_t x8;
    uint64_t x9;
    uint64_t x10;
    uint64_t x11;
    uint64_t x12;
    uint64_t x13;
    uint64_t x14;
    uint64_t x15;
    uint64_t x16;
    uint64_t x17;
    uint64_t x18;
    uint64_t x19;
    uint64_t x20;
    uint64_t x21;
    uint64_t x22;
    uint64_t x23;
    uint64_t x24;
    uint64_t x25;
    uint64_t x26;
    uint64_t x27;
    uint64_t x28;
    uint64_t x29; // fp
    uint64_t x30; // lr
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};
typedef struct arch_context arch_context_t;

#define ARCH_CTX_NUM  x8
#define ARCH_CTX_SP   sp
#define ARCH_CTX_A0   x0
#define ARCH_CTX_A1   x1
#define ARCH_CTX_A2   x2
#define ARCH_CTX_A3   x3
#define ARCH_CTX_A4   x4
#define ARCH_CTX_A5   x5
#define ARCH_CTX_RET0 x0
#define ARCH_CTX_RET1 x1

struct arch_syscall_restart {
    uint64_t x0;
    uint64_t x1;
};
typedef struct arch_syscall_restart arch_syscall_restart_t;

struct percpu;
struct task;

void arch_sched_kick(struct percpu* cpu);
struct task* arch_sched_switch(struct task* from, struct task* to);
errno_t arch_task_init(arch_task_context_t* context, void* entry, uintptr_t arg0, uintptr_t stack_start, bool is_user);
void arch_task_fini(arch_task_context_t* context);
void arch_task_fork(arch_task_context_t* dst);
void arch_context_init_user(arch_context_t* ctx, uintptr_t ip, uintptr_t sp);
[[noreturn]]
void arch_sched_jump_to_context(arch_context_t* context);
[[noreturn]]
void arch_sched_jump_to_user(uintptr_t ip, uintptr_t sp, uintptr_t arg);
