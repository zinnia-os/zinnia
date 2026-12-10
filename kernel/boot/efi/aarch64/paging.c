// SPDX-License-Identifier: BSD-3-Clause

#include <arch/aarch64/asm.h>
#include <arch/aarch64/pmap.h>
#include <boot/efi/loader.h>
#include <boot/efi/loader_arch.h>

constexpr uint64_t CURRENT_EL_EL1 = 1 << 2;
constexpr unsigned MMFR0_TGRAN4_SHIFT = 28;
constexpr uint64_t MMFR0_TGRAN4_MASK = 0xF;
constexpr uint64_t MMFR0_TGRAN4_NONE = 0xF;

uint64_t loader_mair;
uint64_t loader_tcr;

static bool next_table(uint64_t* table, size_t index, uint64_t** out) {
    if (!(table[index] & ARCH_FLAG_VALID)) {
        uint64_t page;
        if (!loader_alloc(PHYS_RECLAIMABLE, PAGE_SIZE, &page))
            return false;
        table[index] = page | ARCH_FLAG_VALID | ARCH_FLAG_TABLE;
    }
    *out = loader_ptr(table[index] & ARCH_PTE_ADDR_MASK);
    return true;
}

bool arch_check_cpu() {
    // TODO: Drop from EL2 to EL1 when the firmware runs at EL2.
    if (asm_mrs("CurrentEL") != CURRENT_EL_EL1)
        return false;

    const uint64_t mmfr0 = asm_mrs("id_aa64mmfr0_el1");
    if (((mmfr0 >> MMFR0_TGRAN4_SHIFT) & MMFR0_TGRAN4_MASK) == MMFR0_TGRAN4_NONE)
        return false;

    uint64_t parange = mmfr0 & ARCH_PARANGE_MASK;
    if (parange > ARCH_PARANGE_48BIT)
        parange = ARCH_PARANGE_48BIT;

    loader_mair = ARCH_MAIR_NORMAL_WB;
    loader_tcr = (ARCH_TCR_VA_SIZE << ARCH_TCR_T0SZ_SHIFT) | ARCH_TCR_IRGN0_WBWA | ARCH_TCR_ORGN0_WBWA |
        ARCH_TCR_SH0_INNER | ARCH_TCR_TG0_4K | (ARCH_TCR_VA_SIZE << ARCH_TCR_T1SZ_SHIFT) | ARCH_TCR_IRGN1_WBWA |
        ARCH_TCR_ORGN1_WBWA | ARCH_TCR_SH1_INNER | ARCH_TCR_TG1_4K | (parange << ARCH_TCR_IPS_SHIFT);
    return true;
}

bool arch_paging_map(uint64_t root, uint64_t virt, uint64_t phys, uint64_t size, uint64_t page_size) {
    const int leaf_level = page_size == ARCH_HUGE_PAGE_SIZE ? 1 : 0;

    uint64_t leaf_flags = ARCH_FLAG_VALID | ARCH_FLAG_ACCESSED | ARCH_FLAG_SH_INNER;
    if (leaf_level == 0)
        leaf_flags |= ARCH_FLAG_PAGE;

    for (uint64_t off = 0; off < size; off += page_size) {
        const uint64_t va = virt + off;
        uint64_t* table = loader_ptr(root);
        for (int level = 3; level > leaf_level; level--) {
            if (!next_table(table, (va >> (12 + 9 * level)) & 0x1ff, &table))
                return false;
        }

        table[(va >> (12 + 9 * leaf_level)) & 0x1ff] = (phys + off) | leaf_flags;
    }

    return true;
}

void arch_sync_memory() {
    asm volatile(
        "dsb ish\n"
        "ic iallu\n"
        "dsb ish\n"
        "isb\n" ::
            : "memory"
    );
}
