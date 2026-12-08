// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/errno.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <sync/mutex.h>

extern mutex_t tree_lock;
extern mutex_t session_lock;

errno_t task_create_current(const char* name, struct process* proc, struct task** out);

// Creates the `/sys/proc` directory of `proc` and its attributes.
void process_sys_add(struct process* proc);
