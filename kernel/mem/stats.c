// SPDX-License-Identifier: BSD-3-Clause

#include <fs/sysfs.h>
#include <lib/init.h>
#include <lib/print.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <mem/vmo.h>
#include <stdcountof.h>
#include <string.h>

static errno_t write_sys_info(void* buf, size_t pages) {
    const uint64_t bytes = (uint64_t)pages * page_size();
    memcpy(buf, &bytes, sizeof(bytes));
    return 0;
}

static errno_t total_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return write_sys_info(buf, mem_phys_total_pages());
}

static errno_t free_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return write_sys_info(buf, mem_phys_free_pages());
}

static errno_t cached_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return write_sys_info(buf, vmo_cached_pages());
}

static errno_t available_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return write_sys_info(buf, mem_phys_free_pages() + vmo_cached_pages());
}

static const struct sys_attr_ops total_ops = {.get = total_get};
static const struct sys_attr_ops free_ops = {.get = free_get};
static const struct sys_attr_ops cached_ops = {.get = cached_get};
static const struct sys_attr_ops available_ops = {.get = available_get};

static const struct sys_attr mem_attrs[] = {
    {.name = "total", .type = SYS_U64, .mode = 0444, .size = sizeof(uint64_t), .ops = &total_ops},
    {.name = "free", .type = SYS_U64, .mode = 0444, .size = sizeof(uint64_t), .ops = &free_ops},
    {.name = "cached", .type = SYS_U64, .mode = 0444, .size = sizeof(uint64_t), .ops = &cached_ops},
    {.name = "available", .type = SYS_U64, .mode = 0444, .size = sizeof(uint64_t), .ops = &available_ops},
};

[[__init]]
static void mem_sysfs_init(struct boot_info*) {
    struct sys_node* mem;
    errno_t status = sys_subsystem_create("mem", &mem);
    if (!status)
        status = sys_attrs_create(mem, mem_attrs, countof(mem_attrs), nullptr);
    if (status)
        log_warn("mem: Unable to create /sys/mem (%i)\n", status);
}
INIT_TASK(mem_sysfs_stage, "mem.sysfs", mem_sysfs_init);
INIT_DEPENDS(mem_sysfs_stage, sysfs_stage);
