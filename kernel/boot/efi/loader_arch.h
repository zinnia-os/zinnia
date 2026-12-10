// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#if defined(__x86_64__)
#include <boot/efi/x86_64/loader_arch.h>
#elif defined(__riscv) && __riscv_xlen == 64
#include <boot/efi/riscv64/loader_arch.h>
#elif defined(__aarch64__)
#include <boot/efi/aarch64/loader_arch.h>
#else
#error "Unsupported architecture"
#endif
