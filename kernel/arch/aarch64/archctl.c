// SPDX-License-Identifier: BSD-3-Clause

#include <core/errno.h>
#include <syscalls/syscall.h>
#include <bits/archctl.h>

struct syscall_ret arch_archctl(uintptr_t op, uintptr_t arg) {
    // aarch64 currently defines no archctls.
    return (struct syscall_ret){.error = EINVAL};
}
