// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/asm.h>
#include <arch/aarch64/pmap.h>
#include <core/assert.h>
#include <core/types.h>
#include <mem/alloc.h>
#include <mem/pmap.h>
#include <stdcountof.h>

static bool attrs_ready = false;
static uint64_t mair_value;
static uint8_t attr_wb;
static uint8_t attr_wt;
static uint8_t attr_nc;
static uint8_t attr_device;
static phys_t empty_root = 0;

static void mmu_setup_attrs() {
    if (attrs_ready)
        return;

    const uint64_t current = asm_mrs("mair_el1");
    attr_wb = 0;
    for (uint8_t i = 0; i < 8; i++) {
        if (((current >> (i * 8)) & 0xFF) == ARCH_MAIR_NORMAL_WB) {
            attr_wb = i;
            break;
        }
    }

    uint8_t* const others[] = {&attr_wt, &attr_nc, &attr_device};
    uint8_t slot = 0;
    for (size_t i = 0; i < countof(others); i++) {
        if (slot == attr_wb)
            slot++;
        *others[i] = slot++;
    }

    const struct {
        uint8_t slot;
        uint8_t value;
    } layout[] = {
        {attr_wb, ARCH_MAIR_NORMAL_WB},
        {attr_wt, ARCH_MAIR_NORMAL_WT},
        {attr_nc, ARCH_MAIR_NORMAL_NC},
        {attr_device, ARCH_MAIR_DEVICE_NGNRNE},
    };
    mair_value = current;
    for (size_t i = 0; i < countof(layout); i++) {
        mair_value &= ~((uint64_t)0xFF << (layout[i].slot * 8));
        mair_value |= (uint64_t)layout[i].value << (layout[i].slot * 8);
    }

    attrs_ready = true;
}

static void switch_user_root(phys_t root) {
    asm_msr("ttbr0_el1", root);
    asm_isb();
    asm volatile("tlbi aside1, xzr" ::: "memory");
    asm_dsb("nsh");
    asm_isb();
}

static void mmu_takeover(struct pmap* pt) {
    mmu_setup_attrs();

    uint64_t parange = asm_mrs("id_aa64mmfr0_el1") & ARCH_PARANGE_MASK;
    if (parange > ARCH_PARANGE_48BIT)
        parange = ARCH_PARANGE_48BIT;

    const uint64_t tcr = (ARCH_TCR_VA_SIZE << ARCH_TCR_T0SZ_SHIFT) | ARCH_TCR_IRGN0_WBWA | ARCH_TCR_ORGN0_WBWA |
        ARCH_TCR_SH0_INNER | ARCH_TCR_TG0_4K | (ARCH_TCR_VA_SIZE << ARCH_TCR_T1SZ_SHIFT) | ARCH_TCR_IRGN1_WBWA |
        ARCH_TCR_ORGN1_WBWA | ARCH_TCR_SH1_INNER | ARCH_TCR_TG1_4K | (parange << ARCH_TCR_IPS_SHIFT);

    asm_dsb("ishst");
    asm_msr("mair_el1", mair_value);
    asm_msr("tcr_el1", tcr);
    asm_isb();
    asm_msr("ttbr1_el1", pt->root);
    asm_isb();
    asm volatile("tlbi vmalle1" ::: "memory");
    asm_dsb("nsh");
    asm_isb();

    if (!empty_root)
        assert(mem_phys_alloc(1, 0, &empty_root) == 0, "Unable to allocate the empty user page table");
    switch_user_root(empty_root);
}

static pte_t perm_bits(enum pte_flags flags, bool device) {
    pte_t result = 0;

    if (!(flags & PTE_WRITE))
        result |= ARCH_FLAG_AP_RO;

    if (flags & PTE_USER) {
        result |= ARCH_FLAG_AP_EL0 | ARCH_FLAG_NOT_GLOBAL | ARCH_FLAG_PXN;
        if (!(flags & PTE_EXEC))
            result |= ARCH_FLAG_UXN;
    } else {
        result |= ARCH_FLAG_UXN;
        if (!(flags & PTE_EXEC))
            result |= ARCH_FLAG_PXN;
    }

    if (device)
        result |= ARCH_FLAG_PXN | ARCH_FLAG_UXN;

    return result;
}

void arch_pte_clear(pte_t* pte) {
    *(volatile pte_t*)pte = 0;
    asm_dsb("ishst");
}

void arch_pte_write(pte_t* pte, pte_t val) {
    asm_dsb("ishst");
    *(volatile pte_t*)pte = val;
    asm_dsb("ishst");
    asm_isb();
}

void arch_pte_flush(uintptr_t vaddr) {
    const uint64_t page = (vaddr >> 12) & ((1LU << 44) - 1);
    asm_dsb("ishst");
    asm volatile("tlbi vaae1is, %0" ::"r"(page) : "memory");
    asm_dsb("ish");
    asm_isb();
}

void arch_pte_flush_all() {
    asm_dsb("ishst");
    asm volatile("tlbi vmalle1is" ::: "memory");
    asm_dsb("ish");
    asm_isb();
}

pte_t arch_pte_build(phys_t addr, enum pte_flags flags, enum cache_mode cache) {
    pte_t result = ((pte_t)addr & ARCH_PTE_ADDR_MASK) | ARCH_FLAG_VALID;

    if (flags & PTE_DIR)
        return result | ARCH_FLAG_TABLE;

    mmu_setup_attrs();

    uint8_t attr = attr_wb;
    switch (cache) {
    case CACHE_ANY:
    case CACHE_WRITE_BACK:
        break;
    case CACHE_WRITE_THROUGH:
        attr = attr_wt;
        break;
    case CACHE_WRITE_COMBINE:
        attr = attr_nc;
        break;
    case CACHE_MMIO:
        attr = attr_device;
        break;
    }

    result |= ARCH_FLAG_PAGE | ARCH_FLAG_ACCESSED | ((pte_t)attr << ARCH_PTE_ATTR_SHIFT);
    if (cache != CACHE_MMIO)
        result |= ARCH_FLAG_SH_INNER;

    return result | perm_bits(flags, cache == CACHE_MMIO);
}

pte_t arch_pte_protect(pte_t old, enum pte_flags flags) {
    const bool device = ((old & ARCH_PTE_ATTR_MASK) >> ARCH_PTE_ATTR_SHIFT) == attr_device;
    const pte_t perm_mask = ARCH_FLAG_AP_EL0 | ARCH_FLAG_AP_RO | ARCH_FLAG_NOT_GLOBAL | ARCH_FLAG_PXN | ARCH_FLAG_UXN;
    return (old & ~perm_mask) | perm_bits(flags, device);
}

void arch_pmap_set(struct pmap* pt) {
    if (pt->is_user) {
        switch_user_root(pt->root);
        return;
    }

    if ((asm_mrs("ttbr1_el1") & ARCH_PTE_ADDR_MASK) != pt->root)
        mmu_takeover(pt);
    else
        switch_user_root(empty_root);
}

void arch_pte_shootdown_kick(struct percpu* cpu) {
    // TODO
}
