// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/elf.h>

#define ARCH_ELF_BITS    64
#define ARCH_ELF_DATA    ELFDATA2LSB
#define ARCH_ELF_MACHINE EM_AARCH64

enum {
    ARCH_R_NONE = 0,
    ARCH_R_64 = 257,
    ARCH_R_COPY = 1024,
    ARCH_R_GLOB_DAT = 1025,
    ARCH_R_JUMP_SLOT = 1026,
    ARCH_R_RELATIVE = 1027,
    ARCH_R_IRELATIVE = 1032,
};
