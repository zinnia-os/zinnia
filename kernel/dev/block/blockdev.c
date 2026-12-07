// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "block: " fmt

#include <core/initgraph.h>
#include <core/print.h>
#include <core/tailq.h>
#include <core/utils.h>
#include <core/vec.h>
#include <dev/block/blockdev.h>
#include <dev/char/chardev.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <mem/usercopy.h>
#include <mem/vma.h>
#include <stdcountof.h>
#include <stddef.h>
#include <string.h>
#include <zinnia/block.h>

static size_t lbas_per_page(struct blockdev* dev) {
    return page_size() / dev->lba_size;
}

static errno_t cache_get_pages(struct vmo* vmo, uint64_t index, struct page** pages, size_t count, size_t* out_valid) {
    struct blockdev* dev = containerof(vmo, struct blockdev, cache);
    const size_t pgsz = page_size();
    const size_t per_page = lbas_per_page(dev);
    const uint64_t lba = index * per_page;

    if (lba >= dev->lba_count) {
        *out_valid = 0;
        return 0;
    }

    const size_t num_lbas = MIN((uint64_t)count * per_page, dev->lba_count - lba);
    size_t done;
    errno_t status = blockdev_rw_pages(dev, BIO_READ, lba, num_lbas, pages, count, &done);
    if (status)
        return status;

    const size_t valid = done / per_page + (done % per_page != 0);
    if (done % per_page != 0) {
        const size_t tail = (done % per_page) * dev->lba_size;
        memset((uint8_t*)HHDM_PTR(page_addr(pages[valid - 1])) + tail, 0, pgsz - tail);
    }
    *out_valid = valid;
    return valid == 0 && num_lbas > 0 ? EIO : 0;
}

static errno_t cache_put_pages(struct vmo* vmo, uint64_t index, struct page** pages, size_t count) {
    struct blockdev* dev = containerof(vmo, struct blockdev, cache);
    const size_t per_page = lbas_per_page(dev);
    const uint64_t lba = index * per_page;
    if (lba >= dev->lba_count)
        return 0;

    const size_t num_lbas = MIN((uint64_t)count * per_page, dev->lba_count - lba);
    size_t done;
    errno_t status = blockdev_rw_pages(dev, BIO_WRITE, lba, num_lbas, pages, count, &done);
    if (status)
        return status;
    return done < num_lbas ? EIO : 0;
}

static void cache_destroy(struct vmo* vmo) {
    struct blockdev* dev = containerof(vmo, struct blockdev, cache);
    if (dev->ops->destroy)
        dev->ops->destroy(dev);
}

static const struct vmo_pager_ops cache_pager = {
    .get_pages = cache_get_pages,
    .put_pages = cache_put_pages,
    .max_cluster = 64,
    .destroy = cache_destroy,
};

void blockdev_init(struct blockdev* dev, const struct blockdev_ops* ops, size_t lba_size, uint64_t lba_count) {
    vmo_init(&dev->cache, &cache_pager);
    dev->ops = ops;
    dev->dev = 0;
    dev->lba_size = lba_size;
    dev->lba_count = lba_count;
    atomic_init(&dev->claimed, false);
}

void blockdev_ref(struct blockdev* dev) {
    vmo_ref(&dev->cache);
}

void blockdev_unref(struct blockdev* dev) {
    vmo_unref(&dev->cache);
}

errno_t blockdev_rw(
    struct blockdev* dev,
    enum bio_op op,
    uint64_t lba,
    size_t num_lbas,
    const struct bio_seg* segs,
    size_t num_segs,
    size_t* out_lbas
) {
    struct bio* bio = bio_alloc(op, num_segs);
    if (!bio)
        return ENOMEM;
    memcpy(bio->segs, segs, num_segs * sizeof(struct bio_seg));
    bio->lba = lba;
    bio->num_lbas = num_lbas;
    bio_submit(dev, bio);
    errno_t status = bio_wait(bio, out_lbas);
    bio_free(bio);
    return status;
}

errno_t blockdev_rw_pages(
    struct blockdev* dev,
    enum bio_op op,
    uint64_t lba,
    size_t num_lbas,
    struct page** pages,
    size_t count,
    size_t* out_lbas
) {
    const size_t pgsz = page_size();
    size_t bytes = num_lbas * dev->lba_size;
    if (bytes > count * pgsz)
        return EINVAL;

    struct bio* bio = bio_alloc(op, count);
    if (!bio)
        return ENOMEM;

    size_t num_segs = 0;
    for (size_t i = 0; i < count && bytes > 0; i++) {
        const size_t len = MIN(bytes, pgsz);
        bio->segs[num_segs++] = (struct bio_seg){.addr = page_addr(pages[i]), .len = len};
        bytes -= len;
    }
    bio->num_segs = num_segs;
    bio->lba = lba;
    bio->num_lbas = num_lbas;
    bio_submit(dev, bio);
    errno_t status = bio_wait(bio, out_lbas);
    bio_free(bio);
    return status;
}

errno_t blockdev_flush(struct blockdev* dev) {
    struct bio* bio = bio_alloc(BIO_FLUSH, 0);
    if (!bio)
        return ENOMEM;
    bio_submit(dev, bio);
    errno_t status = bio_wait(bio, nullptr);
    bio_free(bio);
    return status;
}

static struct blockdev* file_dev(struct vfs_file* file) {
    return file->priv;
}

static uint64_t dev_size(struct blockdev* dev) {
    return dev->lba_count * dev->lba_size;
}

static errno_t blockdev_file_read(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_read) {
    struct blockdev* dev = file_dev(file);
    *out_read = 0;
    if (offset >= dev_size(dev))
        return 0;

    size_t progress;
    errno_t status =
        vmo_read_iter(&dev->cache, offset, buffer, MIN(iovec_iter_len(buffer), dev_size(dev) - offset), &progress);
    *out_read = progress;
    return progress > 0 ? 0 : status;
}

static errno_t blockdev_file_write(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_written) {
    struct blockdev* dev = file_dev(file);
    *out_written = 0;
    if (iovec_iter_len(buffer) == 0)
        return 0;
    if (offset >= dev_size(dev))
        return ENOSPC;

    size_t progress;
    errno_t status =
        vmo_write_iter(&dev->cache, offset, buffer, MIN(iovec_iter_len(buffer), dev_size(dev) - offset), &progress);
    *out_written = progress;
    return progress > 0 ? 0 : status;
}

static errno_t blockdev_file_ioctl(struct vfs_file* file, uintptr_t request, uintptr_t arg, uintptr_t* out_result) {
    struct blockdev* dev = file_dev(file);
    switch (request) {
    case BLKGETSIZE64: {
        const uint64_t size = dev_size(dev);
        if (!usercopy_write((__user void*)arg, &size, sizeof(size)))
            return EFAULT;
        *out_result = 0;
        return 0;
    }
    case BLKSSZGET: {
        const unsigned int lba_size = dev->lba_size;
        if (!usercopy_write((__user void*)arg, &lba_size, sizeof(lba_size)))
            return EFAULT;
        *out_result = 0;
        return 0;
    }
    case BLKRRPART: {
        errno_t status = blockdev_rescan(dev);
        if (!status)
            *out_result = 0;
        return status;
    }
    default:
        if (dev->ops->ioctl)
            return dev->ops->ioctl(dev, file, request, arg, out_result);
        return ENOTTY;
    }
}

static errno_t blockdev_file_sync(struct vfs_file* file, bool data_only) {
    struct blockdev* dev = file_dev(file);
    errno_t status = vmo_sync(&dev->cache, 0, UINT64_MAX);
    if (status)
        return status;
    return blockdev_flush(dev);
}

static errno_t blockdev_file_mmap(
    struct vfs_file* file,
    struct vma* vma,
    uintptr_t addr,
    size_t len,
    enum prot_flags prot,
    enum map_flags flags,
    off_t offset,
    uintptr_t* out_addr
) {
    errno_t status =
        vma_map(vma, &file_dev(file)->cache, addr, len, prot, (flags & MAP_SHARED) ? VMA_SHARED : 0, offset);
    if (status)
        return status;
    *out_addr = addr;
    return 0;
}

static void blockdev_file_release(struct vfs_file* file) {
    blockdev_unref(file_dev(file));
}

static const struct vfs_file_ops blockdev_file_ops = {
    .read = blockdev_file_read,
    .write = blockdev_file_write,
    .ioctl = blockdev_file_ioctl,
    .sync = blockdev_file_sync,
    .mmap = blockdev_file_mmap,
    .release = blockdev_file_release,
};

errno_t blockdev_open(struct blockdev* dev, struct vfs_file* file) {
    blockdev_ref(dev);
    file->priv = dev;
    file->ops = &blockdev_file_ops;
    return 0;
}

errno_t blockdev_from_node(struct vfs_node* node, struct blockdev** out) {
    if (node->type != VNODE_BLOCKDEV)
        return ENOTBLK;
    return sys_blockdev_lookup(node->rdev, out);
}

errno_t blockdev_claim(struct blockdev* dev) {
    bool expected = false;
    if (!atomic_compare_exchange(&dev->claimed, &expected, true, ATOMIC_ACQUIRE, ATOMIC_RELAXED))
        return EBUSY;
    return 0;
}

void blockdev_release(struct blockdev* dev) {
    atomic_store(&dev->claimed, false, ATOMIC_RELEASE);
}

struct block_entry {
    struct blockdev* dev;
    struct sys_node* node;
    struct guid type_guid;
    struct guid unique_guid;
};

struct disk {
    char name[32];
    struct block_entry self;
    vec(struct block_entry*) parts;
    tailq_link(struct disk) link;
};

static tailq_head(struct disk) disks;
static mutex_t disks_lock;
static struct sys_node* block_sys;

static errno_t entry_size_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    const struct blockdev* dev = ((const struct block_entry*)sys_node_priv(attr))->dev;
    return sys_put_u64(buf, dev->lba_count * dev->lba_size);
}

static errno_t entry_lba_size_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u64(buf, ((const struct block_entry*)sys_node_priv(attr))->dev->lba_size);
}

// The arg is the offset of the GUID inside the entry.
static errno_t entry_guid_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    const uint8_t* entry = sys_node_priv(attr);
    memcpy(buf, entry + sys_node_arg(attr) + index, count);
    return 0;
}

// The arg is the offset of the counter inside the device stats.
static errno_t entry_stat_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    const uint8_t* stats = (const uint8_t*)&((const struct block_entry*)sys_node_priv(attr))->dev->stats;
    return sys_put_u64(buf, atomic_load((const _Atomic(uint64_t)*)(stats + sys_node_arg(attr)), ATOMIC_RELAXED));
}

#define ENTRY_STAT(attr_name, field) \
    SYS_ATTR(attr_name, uint64_t, 0444, entry_stat_get, offsetof(struct blockdev_stats, field))

#define ENTRY_COMMON_ATTRS \
    SYS_ATTR("size", uint64_t, 0444, entry_size_get), SYS_ATTR("lba_size", uint64_t, 0444, entry_lba_size_get), \
        ENTRY_STAT("read_ops", ops[BIO_READ]), ENTRY_STAT("write_ops", ops[BIO_WRITE]), \
        ENTRY_STAT("read_bytes", bytes[BIO_READ]), ENTRY_STAT("write_bytes", bytes[BIO_WRITE]), \
        ENTRY_STAT("busy_ns", busy_ns)

static const struct sys_attr disk_attrs[] = {
    ENTRY_COMMON_ATTRS,
};

static const struct sys_attr part_attrs[] = {
    ENTRY_COMMON_ATTRS,
    SYS_ATTR_ARRAY(
        "parttype",
        uint8_t,
        sizeof(struct guid),
        0444,
        entry_guid_get,
        offsetof(struct block_entry, type_guid)
    ),
    SYS_ATTR_ARRAY(
        "partuuid",
        uint8_t,
        sizeof(struct guid),
        0444,
        entry_guid_get,
        offsetof(struct block_entry, unique_guid)
    ),
};

static errno_t entry_register(struct block_entry* entry, const char* name, const struct sys_attr* attrs, size_t count) {
    const struct sys_devfile file = {.type = VNODE_BLOCKDEV, .mode = 0660, .blk = entry->dev};
    errno_t status = sys_device_create(block_sys, name, &file, attrs, count, entry, &entry->node);
    if (!status)
        entry->dev->sys = entry->node;
    return status;
}

static void remove_parts(struct disk* disk) {
    vec_foreach(&disk->parts, i) {
        struct block_entry* part = vec_elem_get(&disk->parts, i);
        part->dev->sys = nullptr;
        sys_node_remove(part->node);
        blockdev_unref(part->dev);
        mem_free(part, sizeof(*part));
    }
    vec_clear(&disk->parts);
}

static void scan_partitions(struct disk* disk) {
    struct gpt_partition* parts;
    size_t count;
    size_t capacity;
    if (gpt_scan(disk->self.dev, &parts, &count, &capacity))
        return;

    for (size_t i = 0; i < count; i++) {
        const struct gpt_partition* gpt = &parts[i];
        if (gpt->end_lba < gpt->start_lba || gpt->end_lba >= disk->self.dev->lba_count) {
            log_warn("Ignoring partition %zu of \"%s\" with invalid range\n", i + 1, disk->name);
            continue;
        }

        struct block_entry* part = mem_alloc(sizeof(*part), 0);
        if (!part)
            break;
        part->type_guid = gpt->type_guid;
        part->unique_guid = gpt->unique_guid;

        errno_t status = partition_new(disk->self.dev, gpt->start_lba, gpt->end_lba - gpt->start_lba + 1, &part->dev);
        if (status) {
            mem_free(part, sizeof(*part));
            log_warn("Unable to create partition \"%sp%zu\" (%i)\n", disk->name, i + 1, status);
            continue;
        }

        char part_name[48];
        ksnprintf(part_name, sizeof(part_name), "%sp%zu", disk->name, i + 1);
        status = entry_register(part, part_name, part_attrs, countof(part_attrs));
        if (!status)
            status = sys_link_create(part->node, "disk", disk->self.node, nullptr);
        if (!status)
            status = vec_push(&disk->parts, part);
        if (status) {
            part->dev->sys = nullptr;
            if (part->node)
                sys_node_remove(part->node);
            blockdev_unref(part->dev);
            mem_free(part, sizeof(*part));
            log_warn("Unable to register \"%s\" (%i)\n", part_name, status);
            continue;
        }

        char type_str[GUID_STR_LEN];
        char uuid_str[GUID_STR_LEN];
        guid_format(&part->type_guid, type_str);
        guid_format(&part->unique_guid, uuid_str);
        log("Partition %zu: \"%s\" Type: %s UUID: %s\n", i + 1, part_name, type_str, uuid_str);
    }

    mem_free(parts, capacity * sizeof(*parts));
}

errno_t blockdev_register(const char* name, struct blockdev* dev, struct sys_node* owner) {
    struct disk* disk = mem_alloc(sizeof(struct disk), 0);
    if (!disk)
        return ENOMEM;
    ksnprintf(disk->name, sizeof(disk->name), "%s", name);
    vec_init(&disk->parts);
    disk->self.dev = dev;

    errno_t status = entry_register(&disk->self, name, disk_attrs, countof(disk_attrs));
    if (!status && owner)
        status = sys_link_create(disk->self.node, "device", owner, nullptr);
    if (status) {
        dev->sys = nullptr;
        if (disk->self.node)
            sys_node_remove(disk->self.node);
        mem_free(disk, sizeof(*disk));
        return status;
    }

    blockdev_ref(dev);
    log("Registered block device \"%s\"\n", name);

    mutex_lock(&disks_lock);
    tailq_insert_tail(&disks, disk, link);
    scan_partitions(disk);
    mutex_unlock(&disks_lock);
    return 0;
}

errno_t blockdev_rescan(struct blockdev* dev) {
    mutex_lock(&disks_lock);
    struct disk* disk;
    for (disk = tailq_first(&disks); disk; disk = tailq_next(disk, link)) {
        if (disk->self.dev == dev)
            break;
    }
    if (!disk) {
        mutex_unlock(&disks_lock);
        return ENOTTY;
    }

    remove_parts(disk);
    scan_partitions(disk);
    mutex_unlock(&disks_lock);
    return 0;
}

errno_t blockdev_sync_all() {
    errno_t result = 0;
    mutex_lock(&disks_lock);
    for (struct disk* disk = tailq_first(&disks); disk; disk = tailq_next(disk, link)) {
        vec_foreach(&disk->parts, i) {
            struct blockdev* part = vec_elem_get(&disk->parts, i)->dev;
            errno_t status = vmo_sync(&part->cache, 0, UINT64_MAX);
            if (status && !result)
                result = status;
        }
        errno_t status = vmo_sync(&disk->self.dev->cache, 0, UINT64_MAX);
        if (!status)
            status = blockdev_flush(disk->self.dev);
        if (status && !result)
            result = status;
    }
    mutex_unlock(&disks_lock);
    return result;
}

static void block_stage_init(struct boot_info* info) {
    tailq_init(&disks);
    mutex_init(&disks_lock);
    errno_t status = sys_subsystem_create("block", &block_sys);
    if (status)
        log_warn("Unable to create /sys/block (%i)\n", status);
}

INIT_TASK(block_stage, "dev.block", block_stage_init);
INIT_DEPENDS(block_stage, sysfs_stage);
