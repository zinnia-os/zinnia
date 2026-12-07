// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/iovec.h>
#include <core/percpu.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <syscalls/syscall.h>

static inline struct process* self() {
    return percpu_get()->sched.current->process;
}

static inline struct syscall_ret result(errno_t error, uintptr_t value) {
    return (struct syscall_ret){.value = error ? 0 : value, .error = error};
}

errno_t copy_user_path(const __user char* path, char** out);
errno_t copy_user_string(const __user char* str, size_t max, char** out);
errno_t copy_iovecs(const __user iovec_t* iov, size_t count, iovec_t* buf, iovec_iter_t* out);

bool timer_clock_valid(uintptr_t clock);
bool clock_is_realtime(uintptr_t clock);

bool can_signal(struct process* sender, struct process* target, signal_t sig);
