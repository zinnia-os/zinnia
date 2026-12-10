// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <stdint.h>

enum : uint64_t {
    ARCH_FLAG_VALID = 1 << 0,
    ARCH_FLAG_TABLE = 1 << 1,
    ARCH_FLAG_PAGE = 1 << 1,
    ARCH_FLAG_AP_EL0 = 1 << 6,
    ARCH_FLAG_AP_RO = 1 << 7,
    ARCH_FLAG_SH_INNER = 3 << 8,
    ARCH_FLAG_ACCESSED = 1 << 10,
    ARCH_FLAG_NOT_GLOBAL = 1 << 11,
    ARCH_FLAG_PXN = 1LU << 53,
    ARCH_FLAG_UXN = 1LU << 54,

    ARCH_PTE_ADDR_MASK = 0x0000'FFFF'FFFF'F000,
};

constexpr unsigned ARCH_PTE_ATTR_SHIFT = 2;
constexpr uint64_t ARCH_PTE_ATTR_MASK = (uint64_t)7 << ARCH_PTE_ATTR_SHIFT;

constexpr uint8_t ARCH_MAIR_NORMAL_WB = 0xFF;
constexpr uint8_t ARCH_MAIR_NORMAL_WT = 0xBB;
constexpr uint8_t ARCH_MAIR_NORMAL_NC = 0x44;
constexpr uint8_t ARCH_MAIR_DEVICE_NGNRNE = 0x00;

enum : uint64_t {
    ARCH_TCR_T0SZ_SHIFT = 0,
    ARCH_TCR_IRGN0_WBWA = 1LU << 8,
    ARCH_TCR_ORGN0_WBWA = 1LU << 10,
    ARCH_TCR_SH0_INNER = 3LU << 12,
    ARCH_TCR_TG0_4K = 0LU << 14,
    ARCH_TCR_T1SZ_SHIFT = 16,
    ARCH_TCR_IRGN1_WBWA = 1LU << 24,
    ARCH_TCR_ORGN1_WBWA = 1LU << 26,
    ARCH_TCR_SH1_INNER = 3LU << 28,
    ARCH_TCR_TG1_4K = 2LU << 30,
    ARCH_TCR_IPS_SHIFT = 32,
};

constexpr uint64_t ARCH_TCR_VA_SIZE = 16;
constexpr uint64_t ARCH_PARANGE_MASK = 0xF;
constexpr uint64_t ARCH_PARANGE_48BIT = 5;
