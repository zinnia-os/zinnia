// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <arch/aarch64/pmap.h>
#include <mem/pmap.h>
#include <stddef.h>
#include <stdint.h>

typedef uint64_t pte_t;

struct percpu;

void arch_pmap_set(struct pmap* pt);
void arch_pte_clear(pte_t* pte);
void arch_pte_write(pte_t* pte, pte_t val);
void arch_pte_flush(uintptr_t vaddr);
void arch_pte_flush_all();
void arch_pte_shootdown_kick(struct percpu* cpu);
pte_t arch_pte_build(phys_t addr, enum pte_flags flags, enum cache_mode cache);
pte_t arch_pte_protect(pte_t old, enum pte_flags flags);

static inline size_t arch_pmap_page_bits() {
    return 12;
}

static inline size_t arch_pmap_level_bits() {
    return 9;
}

static inline size_t arch_pmap_num_levels() {
    return 4;
}

static inline pte_t arch_pte_upgrade(pte_t old, enum pte_flags flags) {
    return old | arch_pte_build(0, flags, CACHE_ANY);
}

static inline bool arch_pte_is_present(pte_t* pte) {
    return *pte & ARCH_FLAG_VALID;
}

static inline phys_t arch_pte_address(pte_t* pte) {
    return (phys_t)(*pte & ARCH_PTE_ADDR_MASK);
}
