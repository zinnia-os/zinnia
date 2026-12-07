// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <core/init.h>
#include <core/initgraph.h>
#include <core/tailq.h>
#include <core/time.h>
#include <core/timer.h>
#include <core/utils.h>
#include <core/workqueue.h>
#include <mem/alloc.h>
#include <mem/layout.h>
#include <mem/page.h>
#include <mem/pmap.h>
#include <mem/vma.h>
#include <sync/mutex.h>
#include <stdcountof.h>
#include <stdint.h>

enum vm_seg_state : uint8_t {
    VM_SEG_FREE,
    VM_SEG_ALLOC,
    VM_SEG_DIRTY,
};

struct vm_seg {
    uintptr_t base;
    size_t size;
    enum vm_seg_state state;
    struct vm_seg* prev;
    struct vm_seg* next;
    tailq_link(struct vm_seg) link;
};

constexpr size_t VM_FREELISTS = 64;
constexpr size_t VM_HASH_MIN = 16;
constexpr size_t VM_HASH_MAX = 131072;
constexpr uint64_t VM_PERIODIC_NS = SECS_TO_NS(10);
constexpr size_t VM_LAZY_MAX = 64 * 1024 * 1024;

typedef tailq_head(struct vm_seg) vm_seg_list_t;

static mutex_t vm_lock;
static vm_seg_list_t vm_freelists[VM_FREELISTS];
static uint64_t vm_freemap;
static vm_seg_list_t vm_hash0[VM_HASH_MIN];
static vm_seg_list_t* vm_hash = vm_hash0;
static size_t vm_hash_size = VM_HASH_MIN;
static size_t vm_nbusy;
static vm_seg_list_t vm_dirty;
static size_t vm_dirty_bytes;
static struct vm_seg* vm_spare;

static size_t vm_log2(size_t size) {
    return (sizeof(size_t) * 8 - 1) - __builtin_clzll(size);
}

static size_t vm_hash_index(uintptr_t base, size_t size) {
    return ((base >> 12) * 0x9E37'79B9'7F4A'7C15ull) >> (64 - vm_log2(size));
}

static vm_seg_list_t* vm_hash_bucket(uintptr_t base) {
    return &vm_hash[vm_hash_index(base, vm_hash_size)];
}

static errno_t vm_seg_refill() {
    if (vm_spare)
        return 0;

    phys_t phys;
    errno_t status = mem_phys_alloc(1, ALLOC_NOZERO, &phys);
    if (status)
        return status;

    struct vm_seg* segs = HHDM_PTR(phys);
    const size_t count = page_size() / sizeof(struct vm_seg);
    for (size_t i = 0; i < count; i++) {
        segs[i].next = vm_spare;
        vm_spare = &segs[i];
    }
    return 0;
}

static struct vm_seg* vm_seg_get() {
    struct vm_seg* seg = vm_spare;
    vm_spare = seg->next;
    return seg;
}

static void vm_seg_put(struct vm_seg* seg) {
    seg->next = vm_spare;
    vm_spare = seg;
}

static void vm_freelist_insert(struct vm_seg* seg) {
    const size_t idx = vm_log2(seg->size);
    seg->state = VM_SEG_FREE;
    tailq_insert_head(&vm_freelists[idx], seg, link);
    vm_freemap |= 1ull << idx;
}

static void vm_freelist_remove(struct vm_seg* seg) {
    const size_t idx = vm_log2(seg->size);
    tailq_remove(&vm_freelists[idx], seg, link);
    if (tailq_empty(&vm_freelists[idx]))
        vm_freemap &= ~(1ull << idx);
}

static void vm_seg_unlink(struct vm_seg* seg) {
    if (seg->prev)
        seg->prev->next = seg->next;
    if (seg->next)
        seg->next->prev = seg->prev;
    vm_seg_put(seg);
}

static void vm_seg_release(struct vm_seg* seg) {
    struct vm_seg* prev = seg->prev;
    if (prev && prev->state == VM_SEG_FREE && prev->base + prev->size == seg->base) {
        vm_freelist_remove(prev);
        prev->size += seg->size;
        vm_seg_unlink(seg);
        seg = prev;
    }

    struct vm_seg* next = seg->next;
    if (next && next->state == VM_SEG_FREE && seg->base + seg->size == next->base) {
        vm_freelist_remove(next);
        seg->size += next->size;
        vm_seg_unlink(next);
    }

    vm_freelist_insert(seg);
}

static void vm_purge() {
    // A single shootdown covers every dirty range at once.
    pmap_shootdown(&kernel_vma.pmap);

    struct vm_seg* seg;
    while ((seg = tailq_first(&vm_dirty))) {
        tailq_remove(&vm_dirty, seg, link);
        vm_seg_release(seg);
    }
    vm_dirty_bytes = 0;
}

static struct vm_seg* vm_find(size_t size) {
    // Any segment on a list above our size class fits for sure.
    // If those are all empty, we fall back to a first fit within our own class.
    const size_t floor = vm_log2(size);
    const size_t start = (size & (size - 1)) ? floor + 1 : floor;
    const uint64_t mask = start < VM_FREELISTS ? vm_freemap & (~0ull << start) : 0;
    if (mask)
        return tailq_first(&vm_freelists[__builtin_ctzll(mask)]);

    for (struct vm_seg* seg = tailq_first(&vm_freelists[floor]); seg; seg = tailq_next(seg, link)) {
        if (seg->size >= size)
            return seg;
    }
    return nullptr;
}

uintptr_t vm_alloc(size_t length) {
    if (length == 0)
        return 0;
    const size_t size = ROUND_UP(length, page_size());

    mutex_lock(&vm_lock);
    if (vm_seg_refill()) {
        mutex_unlock(&vm_lock);
        return 0;
    }

    // Freed ranges only come back after a shootdown, which we put off until we really need the space.
    struct vm_seg* seg = vm_find(size);
    if (!seg && !tailq_empty(&vm_dirty)) {
        vm_purge();
        seg = vm_find(size);
    }
    if (!seg) {
        mutex_unlock(&vm_lock);
        return 0;
    }

    vm_freelist_remove(seg);
    if (seg->size > size) {
        struct vm_seg* rest = vm_seg_get();
        rest->base = seg->base + size;
        rest->size = seg->size - size;
        rest->prev = seg;
        rest->next = seg->next;
        if (seg->next)
            seg->next->prev = rest;
        seg->next = rest;
        seg->size = size;
        vm_freelist_insert(rest);
    }

    const uintptr_t base = seg->base;
    seg->state = VM_SEG_ALLOC;
    tailq_insert_head(vm_hash_bucket(base), seg, link);
    vm_nbusy++;
    mutex_unlock(&vm_lock);
    return base;
}

void vm_free(uintptr_t addr, size_t length) {
    if (addr == 0)
        return;
    const size_t size = ROUND_UP(length, page_size());

    mutex_lock(&vm_lock);
    vm_seg_list_t* bucket = vm_hash_bucket(addr);
    struct vm_seg* seg = tailq_first(bucket);
    while (seg && seg->base != addr)
        seg = tailq_next(seg, link);
    assert(seg, "vm_free of unallocated address %p", (void*)addr);
    assert(
        seg->size == size,
        "vm_free of %p with size %#zx, but it was allocated with %#zx",
        (void*)addr,
        size,
        seg->size
    );

    // Other CPUs might still have stale TLB entries for this range until the next purge.
    tailq_remove(bucket, seg, link);
    vm_nbusy--;
    seg->state = VM_SEG_DIRTY;
    tailq_insert_tail(&vm_dirty, seg, link);
    vm_dirty_bytes += size;
    if (vm_dirty_bytes >= VM_LAZY_MAX)
        vm_purge();
    mutex_unlock(&vm_lock);
}

[[__init]]
static void vm_alloc_init(struct boot_info*) {
    for (size_t i = 0; i < countof(vm_freelists); i++)
        tailq_init(&vm_freelists[i]);
    for (size_t i = 0; i < countof(vm_hash0); i++)
        tailq_init(&vm_hash0[i]);
    tailq_init(&vm_dirty);

    assert(!vm_seg_refill(), "Unable to allocate virtual memory segments");
    struct vm_seg* seg = vm_seg_get();
    seg->base = mem_mapping_addr();
    seg->size = mem_mapping_size();
    seg->prev = nullptr;
    seg->next = nullptr;
    vm_freelist_insert(seg);
}
INIT_TASK(vm_alloc_stage, "mem.vmalloc", vm_alloc_init);
INIT_DEPENDS(vm_alloc_stage, mem_phys_stage);
INIT_ENTAILS(vm_alloc_stage, mem_stage);

static void vm_rehash(size_t new_size) {
    vm_seg_list_t* new_hash = mem_alloc(new_size * sizeof(*new_hash), ALLOC_NOZERO);
    if (!new_hash)
        return;
    for (size_t i = 0; i < new_size; i++)
        tailq_init(&new_hash[i]);

    mutex_lock(&vm_lock);
    vm_seg_list_t* old_hash = vm_hash;
    const size_t old_size = vm_hash_size;
    for (size_t i = 0; i < old_size; i++) {
        struct vm_seg* seg;
        while ((seg = tailq_first(&old_hash[i]))) {
            tailq_remove(&old_hash[i], seg, link);
            tailq_insert_head(&new_hash[vm_hash_index(seg->base, new_size)], seg, link);
        }
    }
    vm_hash = new_hash;
    vm_hash_size = new_size;
    mutex_unlock(&vm_lock);

    if (old_hash != vm_hash0)
        mem_free(old_hash, old_size * sizeof(*old_hash));
}

static struct timer vm_periodic_timer;
static struct work vm_periodic_work;

static void vm_periodic(struct work*) {
    mutex_lock(&vm_lock);
    const size_t current = vm_hash_size;
    const size_t busy = vm_nbusy;
    mutex_unlock(&vm_lock);

    const size_t desired = MIN(MAX(busy ? (size_t)2 << vm_log2(busy) : 1, VM_HASH_MIN), VM_HASH_MAX);

    if (desired >= current * 2 || desired * 4 <= current)
        vm_rehash(desired);

    timer_arm_after(&vm_periodic_timer, VM_PERIODIC_NS);
}

static void vm_periodic_tick(struct timer*) {
    work_queue(workqueue_system, &vm_periodic_work);
}

[[__init]]
static void vm_alloc_timers(struct boot_info*) {
    work_init(&vm_periodic_work, vm_periodic);
    timer_init(&vm_periodic_timer, vm_periodic_tick);
    timer_arm_after(&vm_periodic_timer, VM_PERIODIC_NS);
}
INIT_TASK(vm_alloc_timers_stage, "mem.vmalloc_timers", vm_alloc_timers);
INIT_DEPENDS(vm_alloc_timers_stage, vm_alloc_stage);
INIT_DEPENDS(vm_alloc_timers_stage, mem_cache_stage);
INIT_DEPENDS(vm_alloc_timers_stage, workqueue_stage);
