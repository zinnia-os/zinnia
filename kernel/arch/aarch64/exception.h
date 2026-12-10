// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <bits/sched.h>
#include <stdint.h>

void aarch64_vectors();

void aarch64_exception_handler(arch_context_t* ctx, uint64_t kind);

[[noreturn]]
void aarch64_exception_return(arch_context_t* frame);
