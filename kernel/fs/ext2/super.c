// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "ext2: " fmt

#include <core/clock.h>
#include <core/endian.h>
#include <core/module.h>
#include <core/print.h>
#include <fs/ext2/ext2.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <string.h>

uint32_t ext2_now() {
    return clock_get_realtime_ns() / 1'000'000'000;
}

bool ext2_valid_block(struct ext2_super* sb, uint32_t block) {
    return block >= sb->first_data_block && block < sb->blocks_count;
}

static void super_location(struct ext2_super* sb, uint64_t* blkno, size_t* offset) {
    *blkno = EXT2_SUPER_OFFSET / sb->block_size;
    *offset = EXT2_SUPER_OFFSET % sb->block_size;
}

static void group_desc_location(struct ext2_super* sb, uint32_t group, uint64_t* blkno, size_t* offset) {
    const uint64_t byte = (uint64_t)group * sizeof(struct ext2_group_desc);
    *blkno = sb->first_data_block + 1 + byte / sb->block_size;
    *offset = byte % sb->block_size;
}

static errno_t write_metadata(struct ext2_super* sb, bool clean) {
    uint64_t blkno;
    size_t offset;
    struct buf* buf;

    mutex_lock(&sb->alloc_lock);
    super_location(sb, &blkno, &offset);
    errno_t status = buf_read(sb->dev, blkno, sb->block_size, &buf);
    if (status)
        goto out;

    struct ext2_super_block* disk = (struct ext2_super_block*)((uint8_t*)buf->data + offset);
    disk->s_free_blocks_count = cpu_to_le32(sb->free_blocks);
    disk->s_free_inodes_count = cpu_to_le32(sb->free_inodes);
    disk->s_feature_ro_compat = cpu_to_le32(sb->feature_ro_compat);
    disk->s_mnt_count = cpu_to_le16(sb->mnt_count);
    // Leaving the valid bit off while mounted makes a crash show up as unclean.
    disk->s_state = cpu_to_le16(clean ? sb->state : sb->state & ~EXT2_VALID_FS);
    disk->s_wtime = cpu_to_le32(ext2_now());
    buf_mark_dirty(buf);
    buf_drop(buf);

    for (uint32_t i = 0; i < sb->group_count; i++) {
        group_desc_location(sb, i, &blkno, &offset);
        status = buf_read(sb->dev, blkno, sb->block_size, &buf);
        if (status)
            goto out;

        const struct ext2_group* group = &sb->groups[i];
        struct ext2_group_desc* desc = (struct ext2_group_desc*)((uint8_t*)buf->data + offset);
        desc->bg_free_blocks_count = cpu_to_le16(group->free_blocks);
        desc->bg_free_inodes_count = cpu_to_le16(group->free_inodes);
        desc->bg_used_dirs_count = cpu_to_le16(group->used_dirs);
        buf_mark_dirty(buf);
        buf_drop(buf);
    }

out:
    mutex_unlock(&sb->alloc_lock);
    return status;
}

// Sets the first clear bit in [`start`, `end`) of the bitmap at `bitmap_block`.
static errno_t bitmap_alloc(struct ext2_super* sb, uint32_t bitmap_block, uint32_t start, uint32_t end, uint32_t* out) {
    struct buf* buf;
    errno_t status = buf_read(sb->dev, bitmap_block, sb->block_size, &buf);
    if (status)
        return status;

    uint8_t* bitmap = buf->data;
    for (uint32_t bit = start; bit < end; bit++) {
        // Skip whole bytes that are already full.
        if (bit % 8 == 0 && bitmap[bit / 8] == 0xff) {
            bit += 7;
            continue;
        }
        if (bitmap[bit / 8] & (1 << (bit % 8)))
            continue;

        bitmap[bit / 8] |= 1 << (bit % 8);
        buf_mark_dirty(buf);
        buf_drop(buf);
        *out = bit;
        return 0;
    }

    buf_drop(buf);
    return ENOSPC;
}

// Clears `bit` in the bitmap at `bitmap_block`, or fails with EUCLEAN if it is already clear.
static errno_t bitmap_free(struct ext2_super* sb, uint32_t bitmap_block, uint32_t bit) {
    struct buf* buf;
    errno_t status = buf_read(sb->dev, bitmap_block, sb->block_size, &buf);
    if (status)
        return status;

    uint8_t* bitmap = buf->data;
    if (!(bitmap[bit / 8] & (1 << (bit % 8)))) {
        buf_drop(buf);
        return EUCLEAN;
    }

    bitmap[bit / 8] &= ~(1 << (bit % 8));
    buf_mark_dirty(buf);
    buf_drop(buf);
    return 0;
}

errno_t ext2_alloc_block(struct ext2_super* sb, uint32_t goal_group, uint32_t* out) {
    errno_t status = ENOSPC;

    mutex_lock(&sb->alloc_lock);
    for (uint32_t i = 0; i < sb->group_count; i++) {
        const uint32_t g = (goal_group + i) % sb->group_count;
        struct ext2_group* group = &sb->groups[g];
        // Start looking in the goal group to keep a file's blocks close together.
        if (group->free_blocks == 0)
            continue;

        const uint32_t first = sb->first_data_block + g * sb->blocks_per_group;
        // The last group can be shorter than the others.
        const uint32_t count = MIN(sb->blocks_per_group, sb->blocks_count - first);
        uint32_t bit;
        status = bitmap_alloc(sb, group->block_bitmap, 0, count, &bit);
        if (!status) {
            group->free_blocks--;
            sb->free_blocks--;
            *out = first + bit;
            break;
        }
        if (status != ENOSPC)
            break;

        log_warn("Group %u claims %u free blocks, but its bitmap is full\n", g, group->free_blocks);
        group->free_blocks = 0;
    }
    mutex_unlock(&sb->alloc_lock);
    return status;
}

errno_t ext2_free_block(struct ext2_super* sb, uint32_t block) {
    if (!ext2_valid_block(sb, block))
        return EUCLEAN;

    const uint32_t relative = block - sb->first_data_block;
    const uint32_t g = relative / sb->blocks_per_group;

    // A dirty cached copy would scribble over the block's next owner on writeback.
    buf_invalidate(sb->dev, block, sb->block_size);

    mutex_lock(&sb->alloc_lock);
    struct ext2_group* group = &sb->groups[g];
    errno_t status = bitmap_free(sb, group->block_bitmap, relative % sb->blocks_per_group);
    if (!status) {
        group->free_blocks++;
        sb->free_blocks++;
    } else if (status == EUCLEAN) {
        log_warn("Freeing block %u which is already free\n", block);
    }
    mutex_unlock(&sb->alloc_lock);
    return status;
}

errno_t ext2_alloc_inode(struct ext2_super* sb, uint32_t goal_group, bool dir, uint32_t* out) {
    errno_t status = ENOSPC;

    mutex_lock(&sb->alloc_lock);
    for (uint32_t i = 0; i < sb->group_count; i++) {
        const uint32_t g = (goal_group + i) % sb->group_count;
        struct ext2_group* group = &sb->groups[g];
        if (group->free_inodes == 0)
            continue;

        // Only hand out inodes in [`first_ino`, `inodes_count`].
        const uint32_t first = g * sb->inodes_per_group + 1;
        const uint32_t start = sb->first_ino > first ? sb->first_ino - first : 0;
        const uint32_t end = sb->inodes_count >= first ? MIN(sb->inodes_per_group, sb->inodes_count - first + 1) : 0;
        uint32_t bit;
        status = bitmap_alloc(sb, group->inode_bitmap, start, end, &bit);
        if (!status) {
            group->free_inodes--;
            sb->free_inodes--;
            if (dir)
                group->used_dirs++;
            *out = first + bit;
            break;
        }
        if (status != ENOSPC)
            break;

        log_warn("Group %u claims %u free inodes, but its bitmap is full\n", g, group->free_inodes);
        group->free_inodes = 0;
    }
    mutex_unlock(&sb->alloc_lock);
    return status;
}

errno_t ext2_free_inode(struct ext2_super* sb, uint32_t ino, bool dir) {
    if (ino == 0 || ino > sb->inodes_count)
        return EUCLEAN;

    const uint32_t g = ext2_group_of_ino(sb, ino);

    mutex_lock(&sb->alloc_lock);
    struct ext2_group* group = &sb->groups[g];
    errno_t status = bitmap_free(sb, group->inode_bitmap, (ino - 1) % sb->inodes_per_group);
    if (!status) {
        group->free_inodes++;
        sb->free_inodes++;
        if (dir && group->used_dirs > 0)
            group->used_dirs--;
    } else if (status == EUCLEAN) {
        log_warn("Freeing inode %u which is already free\n", ino);
    }
    mutex_unlock(&sb->alloc_lock);
    return status;
}

void ext2_note_large_file(struct ext2_super* sb) {
    mutex_lock(&sb->alloc_lock);
    // Older drivers break on files over 2 GiB.
    sb->feature_ro_compat |= EXT2_FEATURE_RO_COMPAT_LARGE_FILE;
    mutex_unlock(&sb->alloc_lock);
}

static errno_t ext2_super_sync(struct vfs_super_block* base) {
    struct ext2_super* sb = ext2_sb(base);
    if (!sb->writable)
        return 0;

    // Keep writing the rest even if one step failed.
    errno_t status = ext2_sync_inodes(sb);
    errno_t meta = write_metadata(sb, false);
    if (!status)
        status = meta;
    errno_t flush = buf_sync(sb->dev);
    return status ? status : flush;
}

static errno_t ext2_super_statvfs(struct vfs_super_block* base, struct __statvfs* out) {
    struct ext2_super* sb = ext2_sb(base);

    mutex_lock(&sb->alloc_lock);
    *out = (struct __statvfs){
        .f_bsize = sb->block_size,
        .f_frsize = sb->block_size,
        .f_blocks = sb->blocks_count,
        .f_bfree = sb->free_blocks,
        .f_bavail = sb->free_blocks > sb->r_blocks_count ? sb->free_blocks - sb->r_blocks_count : 0,
        .f_files = sb->inodes_count,
        .f_ffree = sb->free_inodes,
        .f_favail = sb->free_inodes,
        .f_fsid = sb->dev->dev,
        .f_flag = ((base->flags & MNT_RDONLY) ? __ST_RDONLY : 0) | ((base->flags & MNT_NOSUID) ? __ST_NOSUID : 0),
        .f_namemax = EXT2_NAME_LEN,
    };
    mutex_unlock(&sb->alloc_lock);
    memcpy(out->f_basetype, "ext2", sizeof("ext2"));
    return 0;
}

static void ext2_super_destroy(struct vfs_super_block* base) {
    struct ext2_super* sb = ext2_sb(base);

    // Mark the file system clean again.
    if (sb->writable && sb->groups) {
        errno_t status = write_metadata(sb, true);
        if (!status)
            status = buf_sync(sb->dev);
        if (status)
            log_err("Unable to write back file system state (%i)\n", status);
    }

    blockdev_release(sb->dev);
    blockdev_unref(sb->dev);
    mem_free(sb->groups, sb->group_count * sizeof(struct ext2_group));
    radix_destroy(&sb->icache);
    mem_free(sb, sizeof(*sb));
}

static const struct vfs_super_block_ops ext2_super_ops = {
    .sync = ext2_super_sync,
    .statvfs = ext2_super_statvfs,
    .destroy = ext2_super_destroy,
};

static errno_t ext2_mount(const struct vfs_filesystem* fs, enum mount_flags flags, void* arg, struct vfs_mount** out) {
    if (!arg)
        return EINVAL;

    // Open the block device at path `arg`.
    struct process* proc = process_current();

    struct vfs_path root, cwd;
    process_root_cwd(proc, &root, &cwd);

    struct vfs_path target;
    errno_t status =
        vfs_path_lookup(root, cwd, arg, &proc->identity, VFS_LOOKUP_MUST_EXIST | VFS_LOOKUP_FOLLOW_SYMLINKS, &target);
    vfs_path_drop(root);
    vfs_path_drop(cwd);
    if (status)
        return status;

    struct vfs_node* node = vfs_entry_get_inode(target.entry);
    vfs_path_drop(target);
    if (!node)
        return ENOENT;

    struct blockdev* dev;
    status = blockdev_from_node(node, &dev);
    vfs_node_unref(node);
    if (status)
        return status;

    status = blockdev_claim(dev);
    if (status) {
        blockdev_unref(dev);
        return status;
    }

    struct ext2_super* sb = mem_alloc(sizeof(*sb), 0);
    if (!sb) {
        blockdev_release(dev);
        blockdev_unref(dev);
        return ENOMEM;
    }
    status = vfs_super_block_init(&sb->base, &ext2_super_ops, flags);
    if (status) {
        mem_free(sb, sizeof(*sb));
        blockdev_release(dev);
        blockdev_unref(dev);
        return status;
    }
    sys_devnum_free_anon(sb->base.dev);
    sb->base.dev = dev->dev;
    sb->dev = dev;
    mutex_init(&sb->alloc_lock);
    mutex_init(&sb->rename_lock);
    mutex_init(&sb->icache_lock);
    condvar_init(&sb->icache_cv);
    radix_init(&sb->icache);

    struct vfs_node* root_node = nullptr;
    struct vfs_entry* root_entry = nullptr;

    // Read and validate the super block.
    const size_t probe_size = MAX(sizeof(struct ext2_super_block), dev->lba_size);
    if (probe_size > page_size() || probe_size % dev->lba_size != 0) {
        status = EINVAL;
        goto out;
    }

    struct buf* buf;
    status = buf_read(dev, EXT2_SUPER_OFFSET / probe_size, probe_size, &buf);
    if (status)
        goto out;
    struct ext2_super_block disk;
    memcpy(&disk, (uint8_t*)buf->data + EXT2_SUPER_OFFSET % probe_size, sizeof(disk));
    buf_drop(buf);

    if (le16_to_cpu(disk.s_magic) != EXT2_MAGIC) {
        status = EINVAL;
        goto out;
    }

    const uint32_t log_block_size = le32_to_cpu(disk.s_log_block_size);
    if (log_block_size > 2) {
        log_err("Unsupported block size 2^%u KiB\n", log_block_size);
        status = EINVAL;
        goto out;
    }
    sb->block_size = EXT2_MIN_BLOCK_SIZE << log_block_size;
    if (sb->block_size > page_size() || sb->block_size % dev->lba_size != 0) {
        log_err("Block size %zu is incompatible with this device\n", sb->block_size);
        status = EINVAL;
        goto out;
    }

    // Read super block fields.
    const uint32_t rev_level = le32_to_cpu(disk.s_rev_level);
    sb->inode_size = rev_level >= 1 ? le16_to_cpu(disk.s_inode_size) : EXT2_GOOD_OLD_INODE_SIZE;
    sb->first_ino = rev_level >= 1 ? le32_to_cpu(disk.s_first_ino) : EXT2_GOOD_OLD_FIRST_INO;
    sb->feature_incompat = rev_level >= 1 ? le32_to_cpu(disk.s_feature_incompat) : 0;
    sb->feature_ro_compat = rev_level >= 1 ? le32_to_cpu(disk.s_feature_ro_compat) : 0;

    sb->blocks_count = le32_to_cpu(disk.s_blocks_count);
    sb->inodes_count = le32_to_cpu(disk.s_inodes_count);
    sb->r_blocks_count = le32_to_cpu(disk.s_r_blocks_count);
    sb->free_blocks = le32_to_cpu(disk.s_free_blocks_count);
    sb->free_inodes = le32_to_cpu(disk.s_free_inodes_count);
    sb->first_data_block = le32_to_cpu(disk.s_first_data_block);
    sb->blocks_per_group = le32_to_cpu(disk.s_blocks_per_group);
    sb->inodes_per_group = le32_to_cpu(disk.s_inodes_per_group);
    sb->state = le16_to_cpu(disk.s_state);
    sb->mnt_count = le16_to_cpu(disk.s_mnt_count);

    // Quick sanity check.
    if (sb->inode_size < EXT2_GOOD_OLD_INODE_SIZE || (sb->inode_size & (sb->inode_size - 1)) != 0 ||
        sb->inode_size > sb->block_size || sb->blocks_per_group == 0 || sb->blocks_per_group > sb->block_size * 8 ||
        sb->inodes_per_group == 0 || sb->inodes_per_group > sb->block_size * 8 ||
        sb->first_data_block >= sb->blocks_count || sb->first_ino < EXT2_GOOD_OLD_FIRST_INO ||
        sb->first_ino > sb->inodes_count ||
        (uint64_t)sb->blocks_count * (sb->block_size / dev->lba_size) > dev->lba_count) {
        log_err("Super block is corrupted\n");
        status = EINVAL;
        goto out;
    }

    sb->group_count = (sb->blocks_count - sb->first_data_block + sb->blocks_per_group - 1) / sb->blocks_per_group;
    if ((uint64_t)sb->group_count * sb->inodes_per_group < sb->inodes_count) {
        log_err("Inode count exceeds the group layout\n");
        status = EINVAL;
        goto out;
    }

    const uint32_t unsup_incompat = sb->feature_incompat & ~EXT2_SUPPORTED_INCOMPAT;
    if (unsup_incompat) {
        log_err("Unsupported incompatible features %#x\n", unsup_incompat);
        status = EINVAL;
        goto out;
    }

    const uint32_t unsup_ro_compat = sb->feature_ro_compat & ~EXT2_SUPPORTED_RO_COMPAT;
    if (unsup_ro_compat && !(flags & MNT_RDONLY)) {
        log_err("Unsupported read-only compatible features %#x, mount read-only\n", unsup_ro_compat);
        status = EROFS;
        goto out;
    }

    // Limit the file size by the block map reach and the sector count.
    // TODO: This code could probably be more compressed, but that makes it harder to understand what is going on.
    const uint64_t ptrs_per_block = sb->block_size / sizeof(uint32_t);
    const uint64_t ind_data = ptrs_per_block;
    const uint64_t dind_data = ptrs_per_block * ind_data;
    const uint64_t tind_data = ptrs_per_block * dind_data;
    const uint64_t mappable_blocks = EXT2_NDIR_BLOCKS + ind_data + dind_data + tind_data;

    const uint64_t ind_meta = 1;
    const uint64_t dind_meta = 1 + ptrs_per_block * ind_meta;
    const uint64_t tind_meta = 1 + ptrs_per_block * dind_meta;
    const uint64_t indirect_blocks = ind_meta + dind_meta + tind_meta;

    const uint64_t sectors_per_block = sb->block_size / EXT2_SECTOR_SIZE;
    const uint64_t countable_blocks = UINT32_MAX / sectors_per_block;
    const uint64_t countable_data = countable_blocks - indirect_blocks;

    sb->max_file_size = MIN(mappable_blocks, countable_data) * sb->block_size;
    if (!(sb->feature_ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE))
        sb->max_file_size = MIN(sb->max_file_size, EXT2_LARGE_FILE_THRESHOLD - 1);

    // Read and validate the group descriptors.
    sb->groups = mem_alloc(sb->group_count * sizeof(struct ext2_group), 0);
    if (!sb->groups) {
        status = ENOMEM;
        goto out;
    }

    for (uint32_t i = 0; i < sb->group_count; i++) {
        uint64_t blkno;
        size_t offset;
        group_desc_location(sb, i, &blkno, &offset);

        status = buf_read(sb->dev, blkno, sb->block_size, &buf);
        if (status)
            goto out;
        const struct ext2_group_desc* desc = (struct ext2_group_desc*)((uint8_t*)buf->data + offset);
        sb->groups[i] = (struct ext2_group){
            .block_bitmap = le32_to_cpu(desc->bg_block_bitmap),
            .inode_bitmap = le32_to_cpu(desc->bg_inode_bitmap),
            .inode_table = le32_to_cpu(desc->bg_inode_table),
            .free_blocks = le16_to_cpu(desc->bg_free_blocks_count),
            .free_inodes = le16_to_cpu(desc->bg_free_inodes_count),
            .used_dirs = le16_to_cpu(desc->bg_used_dirs_count),
        };
        buf_drop(buf);

        const uint64_t table_blocks =
            ((uint64_t)sb->inodes_per_group * sb->inode_size + sb->block_size - 1) / sb->block_size;
        const struct ext2_group* group = &sb->groups[i];
        if (!ext2_valid_block(sb, group->block_bitmap) || !ext2_valid_block(sb, group->inode_bitmap) ||
            !ext2_valid_block(sb, group->inode_table) || group->inode_table + table_blocks > sb->blocks_count) {
            log_err("Group descriptor %u is corrupted\n", i);
            status = EINVAL;
            goto out;
        }
    }

    if (!(flags & MNT_RDONLY)) {
        if (!(sb->state & EXT2_VALID_FS))
            log_warn("Mounting a file system that was not cleanly unmounted, run fsck\n");
        // Get the unclean state on disk right away, before anything else changes.
        sb->writable = true;
        sb->mnt_count++;
        status = write_metadata(sb, false);
        if (!status)
            status = buf_sync(dev);
        if (status)
            goto out;
    }

    status = ext2_get_node(sb, EXT2_ROOT_INO, &root_node);
    if (status)
        goto out;
    if (root_node->type != VNODE_DIRECTORY) {
        log_err("Root inode is not a directory\n");
        status = EUCLEAN;
        goto out;
    }

    status = vfs_entry_new("", 0, nullptr, &root_entry);
    if (status)
        goto out;
    vfs_entry_set_inode(root_entry, root_node);

    status = vfs_mount_new(flags, root_entry, out);
    if (!status)
        log("Mounted %s with %u blocks of %zu bytes, %u inodes%s\n",
            (const char*)arg,
            sb->blocks_count,
            sb->block_size,
            sb->inodes_count,
            sb->writable ? "" : " (read-only)");

out:
    if (root_entry)
        vfs_entry_unref(root_entry);
    if (root_node)
        vfs_node_unref(root_node);
    vfs_super_block_unref(&sb->base);
    return status;
}

static const struct vfs_filesystem ext2_fs = {
    .name = "ext2",
    .mount = ext2_mount,
};

static errno_t ext2_init(struct module* module) {
    return vfs_register_filesystem(&ext2_fs);
}

MODULE_ENTRY(ext2_init);
MODULE_DESC("ext2 file system");
MODULE_AUTHOR("Marvin Friedrich");
MODULE_LICENSE("BSD-3-Clause");
MODULE_VERSION("1.0");
