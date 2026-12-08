// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "ext2: " fmt

#include <core/endian.h>
#include <core/print.h>
#include <core/utils.h>
#include <dev/char/chardev.h>
#include <fs/ext2/ext2.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <mem/vma.h>
#include <stdcountof.h>
#include <string.h>

static void* const FRESH = (void*)1;

constexpr size_t FRESH_BATCH = 16;
constexpr size_t ICACHE_BATCH = 32;

// Converts an inode between disk and CPU byte order. This works in both directions.
static void inode_swap(struct ext2_inode* dst, const struct ext2_inode* src) {
    *dst = (struct ext2_inode){
        .i_mode = le16_to_cpu(src->i_mode),
        .i_uid = le16_to_cpu(src->i_uid),
        .i_size = le32_to_cpu(src->i_size),
        .i_atime = le32_to_cpu(src->i_atime),
        .i_ctime = le32_to_cpu(src->i_ctime),
        .i_mtime = le32_to_cpu(src->i_mtime),
        .i_dtime = le32_to_cpu(src->i_dtime),
        .i_gid = le16_to_cpu(src->i_gid),
        .i_links_count = le16_to_cpu(src->i_links_count),
        .i_blocks = le32_to_cpu(src->i_blocks),
        .i_flags = le32_to_cpu(src->i_flags),
        .i_osd1 = le32_to_cpu(src->i_osd1),
        .i_generation = le32_to_cpu(src->i_generation),
        .i_file_acl = le32_to_cpu(src->i_file_acl),
        .i_size_high = le32_to_cpu(src->i_size_high),
        .i_faddr = le32_to_cpu(src->i_faddr),
        .i_frag = src->i_frag,
        .i_fsize = src->i_fsize,
        .i_pad1 = le16_to_cpu(src->i_pad1),
        .i_uid_high = le16_to_cpu(src->i_uid_high),
        .i_gid_high = le16_to_cpu(src->i_gid_high),
        .i_reserved2 = le32_to_cpu(src->i_reserved2),
    };

    for (size_t i = 0; i < EXT2_N_BLOCKS; i++)
        dst->i_block[i] = le32_to_cpu(src->i_block[i]);
}

static errno_t inode_location(struct ext2_super* sb, uint32_t ino, uint64_t* blkno, size_t* offset) {
    if (ino == 0 || ino > sb->inodes_count)
        return EUCLEAN;

    // Inode numbers start at 1.
    const uint32_t group = ext2_group_of_ino(sb, ino);
    const uint64_t byte = (uint64_t)((ino - 1) % sb->inodes_per_group) * sb->inode_size;

    *blkno = sb->groups[group].inode_table + byte / sb->block_size;
    *offset = byte % sb->block_size;
    return 0;
}

errno_t ext2_read_inode(struct ext2_super* sb, uint32_t ino, struct ext2_inode* out) {
    uint64_t blkno;
    size_t offset;
    errno_t status = inode_location(sb, ino, &blkno, &offset);
    if (status)
        return status;

    struct buf* buf;
    status = buf_read(sb->dev, blkno, sb->block_size, &buf);
    if (status)
        return status;

    inode_swap(out, (struct ext2_inode*)((uint8_t*)buf->data + offset));
    buf_drop(buf);
    return 0;
}

errno_t ext2_write_inode(struct ext2_super* sb, uint32_t ino, const struct ext2_inode* raw, bool clear) {
    uint64_t blkno;
    size_t offset;
    errno_t status = inode_location(sb, ino, &blkno, &offset);
    if (status)
        return status;

    struct buf* buf;
    status = buf_read(sb->dev, blkno, sb->block_size, &buf);
    if (status)
        return status;
    uint8_t* slot = (uint8_t*)buf->data + offset;
    // A new inode shouldn't inherit whatever the old one left past the end of our struct.
    if (clear)
        memset(slot, 0, sb->inode_size);
    inode_swap((struct ext2_inode*)slot, raw);
    buf_mark_dirty(buf);
    buf_drop(buf);
    return 0;
}

errno_t ext2_store(struct ext2_inode_info* info) {
    return ext2_write_inode(info->sb, info->ino, &info->raw, false);
}

void ext2_set_size(struct ext2_inode_info* info, uint64_t size) {
    info->raw.i_size = size;
    // Only regular files use the high size field.
    if ((info->raw.i_mode & __S_IFMT) == __S_IFREG) {
        info->raw.i_size_high = size >> 32;
        if (size >= EXT2_LARGE_FILE_THRESHOLD)
            ext2_note_large_file(info->sb);
    }
}

void ext2_touch(struct ext2_inode_info* info, bool modify) {
    const uint32_t now = ext2_now();
    info->raw.i_ctime = now;
    if (modify)
        info->raw.i_mtime = now;
}

void ext2_update_vnode(struct vfs_node* node, struct ext2_inode_info* info) {
    const struct ext2_inode* raw = &info->raw;

    mutex_lock(&node->lock);
    node->size = ext2_size(raw);
    node->blocks = raw->i_blocks;
    node->nlink = raw->i_links_count;
    node->mode = raw->i_mode & 07777;
    node->uid = ext2_uid(raw);
    node->gid = ext2_gid(raw);
    node->atime = time_from_sec(raw->i_atime);
    node->mtime = time_from_sec(raw->i_mtime);
    node->ctime = time_from_sec(raw->i_ctime);
    mutex_unlock(&node->lock);
}

bool ext2_has_blocks(struct ext2_inode_info* info) {
    const struct ext2_inode* raw = &info->raw;

    switch (raw->i_mode & __S_IFMT) {
    case __S_IFREG:
    case __S_IFDIR:
        return true;
    case __S_IFLNK: {
        // Fast symlinks own no blocks, but an ACL block still counts in `i_blocks`.
        const uint32_t acl_sectors = raw->i_file_acl ? info->sb->block_size / EXT2_SECTOR_SIZE : 0;
        return raw->i_blocks > acl_sectors;
    }
    default:
        return false;
    }
}

// Splits `lblk` into one index per level of the block map and returns the depth.
static size_t block_path(struct ext2_super* sb, uint64_t lblk, uint32_t offsets[4]) {
    const uint64_t ptrs = sb->block_size / sizeof(uint32_t);

    if (lblk < EXT2_NDIR_BLOCKS) {
        offsets[0] = lblk;
        return 1;
    }

    lblk -= EXT2_NDIR_BLOCKS;
    if (lblk < ptrs) {
        offsets[0] = EXT2_IND_BLOCK;
        offsets[1] = lblk;
        return 2;
    }

    lblk -= ptrs;
    if (lblk < ptrs * ptrs) {
        offsets[0] = EXT2_DIND_BLOCK;
        offsets[1] = lblk / ptrs;
        offsets[2] = lblk % ptrs;
        return 3;
    }

    lblk -= ptrs * ptrs;
    if (lblk < ptrs * ptrs * ptrs) {
        offsets[0] = EXT2_TIND_BLOCK;
        offsets[1] = lblk / (ptrs * ptrs);
        offsets[2] = (lblk / ptrs) % ptrs;
        offsets[3] = lblk % ptrs;
        return 4;
    }

    return 0;
}

static errno_t alloc_mapped(struct ext2_inode_info* info, bool indirect, uint32_t* out) {
    struct ext2_super* sb = info->sb;
    errno_t status = ext2_alloc_block(sb, ext2_group_of_ino(sb, info->ino), out);
    if (status)
        return status;

    // New indirect blocks get zeroed, stale pointers would look like mapped blocks.
    if (indirect) {
        struct buf* buf;
        status = buf_get(sb->dev, *out, sb->block_size, &buf);
        if (status) {
            ext2_free_block(sb, *out);
            return status;
        }
        buf_mark_dirty(buf);
        buf_drop(buf);
    }

    // i_blocks counts 512-byte sectors.
    info->raw.i_blocks += sb->block_size / EXT2_SECTOR_SIZE;
    return 0;
}

static errno_t alloc_data(struct ext2_inode_info* info, uint64_t lblk, uint32_t* out) {
    errno_t status = alloc_mapped(info, false, out);
    // Only regular files go through the page cache.
    if (status || (info->raw.i_mode & __S_IFMT) != __S_IFREG)
        return status;

    // Reads see zeros until real data lands in this block.
    status = radix_insert(&info->fresh, lblk, FRESH);
    if (status) {
        ext2_free_block(info->sb, *out);
        info->raw.i_blocks -= info->sb->block_size / EXT2_SECTOR_SIZE;
    }
    return status;
}

// Checks `*block`, or allocates it if it's a hole and `alloc` is set.
static errno_t map_entry(
    struct ext2_inode_info* info,
    uint64_t lblk,
    bool alloc,
    bool leaf,
    uint32_t* block,
    bool* out_hole
) {
    *out_hole = false;
    if (*block)
        return ext2_valid_block(info->sb, *block) ? 0 : EUCLEAN;
    if (!alloc) {
        *out_hole = true;
        return 0;
    }
    return leaf ? alloc_data(info, lblk, block) : alloc_mapped(info, true, block);
}

errno_t ext2_bmap(struct ext2_inode_info* info, uint64_t lblk, bool alloc, uint32_t* out) {
    struct ext2_super* sb = info->sb;

    uint32_t offsets[4];
    const size_t depth = block_path(sb, lblk, offsets);
    if (depth == 0)
        return EFBIG;

    // A zero entry at any level is a hole.
    bool hole;
    uint32_t block = info->raw.i_block[offsets[0]];
    errno_t status = map_entry(info, lblk, alloc, depth == 1, &block, &hole);
    if (status)
        return status;
    if (hole) {
        *out = 0;
        return 0;
    }
    info->raw.i_block[offsets[0]] = block;

    for (size_t level = 1; level < depth; level++) {
        struct buf* buf;
        status = buf_read(sb->dev, block, sb->block_size, &buf);
        if (status)
            return status;

        uint32_t* entries = buf->data;
        const uint32_t old = le32_to_cpu(entries[offsets[level]]);
        uint32_t next = old;
        status = map_entry(info, lblk, alloc, level + 1 == depth, &next, &hole);
        // Write new entries back into the parent block.
        if (!status && next != old) {
            entries[offsets[level]] = cpu_to_le32(next);
            buf_mark_dirty(buf);
        }
        buf_drop(buf);

        if (status)
            return status;
        if (hole) {
            *out = 0;
            return 0;
        }
        block = next;
    }

    *out = block;
    return 0;
}

static errno_t free_tree(struct ext2_super* sb, uint32_t block, size_t level, uint32_t* freed) {
    if (!ext2_valid_block(sb, block))
        return EUCLEAN;

    errno_t status = 0;
    if (level > 0) {
        struct buf* buf;
        status = buf_read(sb->dev, block, sb->block_size, &buf);
        if (status)
            return status;
        const uint32_t* entries = buf->data;
        for (size_t i = 0; i < sb->block_size / sizeof(uint32_t) && !status; i++) {
            const uint32_t child = le32_to_cpu(entries[i]);
            if (child)
                status = free_tree(sb, child, level - 1, freed);
        }
        buf_drop(buf);
        if (status)
            return status;
    }

    status = ext2_free_block(sb, block);
    if (!status)
        (*freed)++;
    return status;
}

static errno_t truncate_tree(
    struct ext2_super* sb,
    uint32_t* slot,
    size_t level,
    uint64_t base,
    uint64_t keep,
    uint32_t* freed
) {
    const uint32_t block = *slot;
    if (!block)
        return 0;
    if (!ext2_valid_block(sb, block))
        return EUCLEAN;

    const uint64_t ptrs = sb->block_size / sizeof(uint32_t);
    uint64_t span = 1;
    for (size_t i = 1; i < level; i++)
        span *= ptrs;
    // Nothing under this block gets cut.
    if (base + span * ptrs <= keep)
        return 0;

    struct buf* buf;
    errno_t status = buf_read(sb->dev, block, sb->block_size, &buf);
    if (status)
        return status;

    uint32_t* entries = buf->data;
    bool dirty = false;
    for (uint64_t i = 0; i < ptrs && !status; i++) {
        uint32_t child = le32_to_cpu(entries[i]);
        if (!child)
            continue;

        const uint64_t entry_base = base + i * span;
        if (entry_base >= keep) {
            status = free_tree(sb, child, level - 1, freed);
            entries[i] = 0;
            dirty = true;
        } else if (level > 1) {
            status = truncate_tree(sb, &child, level - 1, entry_base, keep, freed);
            if (!child) {
                entries[i] = 0;
                dirty = true;
            }
        }
    }
    if (dirty)
        buf_mark_dirty(buf);
    buf_drop(buf);

    // The indirect block itself is past the end too, free it.
    if (!status && base >= keep) {
        status = ext2_free_block(sb, block);
        if (!status) {
            *slot = 0;
            (*freed)++;
        }
    }
    return status;
}

static void drop_fresh(struct ext2_inode_info* info, uint64_t keep) {
    void* found[FRESH_BATCH];
    uint64_t indices[FRESH_BATCH];
    size_t count;
    // Freed blocks don't need their fresh marks anymore.
    while ((count = radix_gang_lookup(&info->fresh, keep, countof(found), found, indices)) != 0) {
        for (size_t i = 0; i < count; i++)
            radix_remove(&info->fresh, indices[i]);
    }
}

errno_t ext2_truncate_blocks(struct ext2_inode_info* info, uint64_t keep) {
    struct ext2_super* sb = info->sb;
    struct ext2_inode* raw = &info->raw;
    const uint64_t ptrs = sb->block_size / sizeof(uint32_t);
    uint32_t freed = 0;
    errno_t status = 0;

    drop_fresh(info, keep);

    for (size_t i = 0; i < EXT2_NDIR_BLOCKS && !status; i++) {
        // Direct blocks first, then the indirect trees.
        if (i < keep || !raw->i_block[i])
            continue;
        status = ext2_free_block(sb, raw->i_block[i]);
        if (!status) {
            raw->i_block[i] = 0;
            freed++;
        }
    }

    const uint64_t ind_base = EXT2_NDIR_BLOCKS;
    const uint64_t dind_base = ind_base + ptrs;
    const uint64_t tind_base = dind_base + ptrs * ptrs;
    if (!status)
        status = truncate_tree(sb, &raw->i_block[EXT2_IND_BLOCK], 1, ind_base, keep, &freed);
    if (!status)
        status = truncate_tree(sb, &raw->i_block[EXT2_DIND_BLOCK], 2, dind_base, keep, &freed);
    if (!status)
        status = truncate_tree(sb, &raw->i_block[EXT2_TIND_BLOCK], 3, tind_base, keep, &freed);

    const uint32_t sectors = freed * (sb->block_size / EXT2_SECTOR_SIZE);
    // i_blocks might already be off on disk, don't wrap around.
    raw->i_blocks = raw->i_blocks > sectors ? raw->i_blocks - sectors : 0;
    return status;
}

struct extent {
    struct ext2_super* sb;
    enum bio_op op;
    uint32_t start;
    size_t blocks;
    struct bio_seg* segs;
    size_t num_segs;
};

static errno_t extent_flush(struct extent* ext) {
    if (ext->blocks == 0)
        return 0;

    struct ext2_super* sb = ext->sb;
    const size_t per_block = sb->block_size / sb->dev->lba_size;
    const size_t num_lbas = ext->blocks * per_block;

    size_t done = 0;
    errno_t status =
        blockdev_rw(sb->dev, ext->op, (uint64_t)ext->start * per_block, num_lbas, ext->segs, ext->num_segs, &done);

    ext->blocks = 0;
    ext->num_segs = 0;

    if (!status && done < num_lbas)
        status = EIO;
    return status;
}

static errno_t extent_add(struct extent* ext, uint32_t block, phys_t addr) {
    const size_t len = ext->sb->block_size;

    // The block continues the run, so we grow it instead of flushing.
    if (ext->blocks && block == ext->start + ext->blocks) {
        struct bio_seg* last = &ext->segs[ext->num_segs - 1];
        if (last->addr + last->len == addr)
            last->len += len;
        else
            ext->segs[ext->num_segs++] = (struct bio_seg){.addr = addr, .len = len};

        ext->blocks++;
        return 0;
    }

    errno_t status = extent_flush(ext);

    ext->start = block;
    ext->blocks = 1;
    ext->segs[0] = (struct bio_seg){.addr = addr, .len = len};
    ext->num_segs = 1;
    return status;
}

static errno_t info_get_pages(struct vmo* vmo, uint64_t index, struct page** pages, size_t count, size_t* out_valid) {
    struct ext2_inode_info* info = containerof(vmo, struct ext2_inode_info, vmo);
    struct ext2_super* sb = info->sb;
    const size_t pgsz = page_size();
    const size_t per_page = pgsz / sb->block_size;

    rwlock_read_lock(&info->lock);

    // Only pages that overlap the file get filled.
    const uint64_t size = ext2_size(&info->raw);
    const uint64_t limit = size / pgsz + (size % pgsz != 0);
    const size_t valid = index >= limit ? 0 : MIN(count, limit - index);

    // Holes are never read, so they stay zero.
    for (size_t i = 0; i < valid; i++)
        memset(HHDM_PTR(page_addr(pages[i])), 0, pgsz);

    errno_t status = 0;
    struct extent ext = {.sb = sb, .op = BIO_READ};
    if (valid) {
        ext.segs = mem_alloc(valid * per_page * sizeof(struct bio_seg), ALLOC_NOZERO);
        if (!ext.segs)
            status = ENOMEM;
    }

    for (size_t b = 0; b < valid * per_page && !status; b++) {
        const uint64_t lblk = index * per_page + b;
        if (lblk * sb->block_size >= size)
            break;

        uint32_t block;
        status = ext2_bmap(info, lblk, false, &block);
        if (status)
            break;

        // Fresh blocks still hold garbage, read them like holes.
        if (!block || radix_lookup(&info->fresh, lblk)) {
            status = extent_flush(&ext);
            continue;
        }

        status = extent_add(&ext, block, page_addr(pages[b / per_page]) + (b % per_page) * sb->block_size);
    }

    if (!status)
        status = extent_flush(&ext);

    rwlock_read_unlock(&info->lock);
    mem_free(ext.segs, valid * per_page * sizeof(struct bio_seg));

    // The last block could hold stale data past EOF.
    if (!status && valid && valid == limit - index && size % pgsz != 0)
        memset((uint8_t*)HHDM_PTR(page_addr(pages[valid - 1])) + size % pgsz, 0, pgsz - size % pgsz);

    *out_valid = status ? 0 : valid;
    return status;
}

static errno_t flush_fresh(struct ext2_inode_info* info) {
    struct ext2_super* sb = info->sb;
    if (radix_empty(&info->fresh))
        return 0;

    struct page* zero;
    errno_t status = page_alloc(0, &zero);
    if (status)
        return status;

    struct bio_seg seg;
    struct extent ext = {.sb = sb, .op = BIO_WRITE, .segs = &seg};
    void* found[FRESH_BATCH];
    uint64_t indices[FRESH_BATCH];
    size_t count;
    // Blocks that never got real data still need zeroing on disk.
    while (!status && (count = radix_gang_lookup(&info->fresh, 0, countof(found), found, indices)) != 0) {
        for (size_t i = 0; i < count && !status; i++) {
            uint32_t block;
            status = ext2_bmap(info, indices[i], false, &block);
            if (!status && block) {
                status = extent_add(&ext, block, page_addr(zero));
                if (!status)
                    status = extent_flush(&ext);
            }
            if (!status)
                radix_remove(&info->fresh, indices[i]);
        }
    }
    page_unhold(zero);
    return status;
}

static errno_t sync_data(struct ext2_inode_info* info) {
    // Writing back the page cache covers most fresh blocks anyway.
    errno_t status = vmo_sync(&info->vmo, 0, UINT64_MAX);
    if (status)
        return status;

    rwlock_write_lock(&info->lock);
    status = flush_fresh(info);
    rwlock_write_unlock(&info->lock);
    return status;
}

static void refresh_vnode(struct ext2_inode_info* info) {
    struct ext2_super* sb = info->sb;
    mutex_lock(&sb->icache_lock);
    struct vfs_node* node = info->vnode;
    // The vnode might already be on its way out.
    if (node && !refcount_inc_not_zero(&node->rc))
        node = nullptr;
    mutex_unlock(&sb->icache_lock);

    if (node) {
        ext2_update_vnode(node, info);
        vfs_node_unref(node);
    }
}

static errno_t info_put_pages(struct vmo* vmo, uint64_t index, struct page** pages, size_t count) {
    struct ext2_inode_info* info = containerof(vmo, struct ext2_inode_info, vmo);
    struct ext2_super* sb = info->sb;
    const size_t pgsz = page_size();
    const size_t per_page = pgsz / sb->block_size;

    if (!sb->writable)
        return EROFS;

    struct extent ext = {.sb = sb, .op = BIO_WRITE};
    ext.segs = mem_alloc(count * per_page * sizeof(struct bio_seg), ALLOC_NOZERO);
    if (!ext.segs)
        return ENOMEM;

    rwlock_write_lock(&info->lock);
    const uint64_t size = ext2_size(&info->raw);
    const uint32_t old_blocks = info->raw.i_blocks;
    errno_t status = 0;
    for (size_t b = 0; b < count * per_page && !status; b++) {
        const uint64_t lblk = index * per_page + b;
        // Pages can reach past the end of the file, don't allocate blocks there.
        if (lblk * sb->block_size >= size)
            break;

        uint32_t block;
        status = ext2_bmap(info, lblk, true, &block);
        if (status)
            break;
        // Real data is landing here, no zeroing needed anymore.
        radix_remove(&info->fresh, lblk);
        status = extent_add(&ext, block, page_addr(pages[b / per_page]) + (b % per_page) * sb->block_size);
    }
    if (!status)
        status = extent_flush(&ext);

    // The write allocated new blocks, the inode has to know about them.
    if (info->raw.i_blocks != old_blocks) {
        errno_t store = ext2_store(info);
        if (!status)
            status = store;
        refresh_vnode(info);
    }
    rwlock_write_unlock(&info->lock);
    mem_free(ext.segs, count * per_page * sizeof(struct bio_seg));
    return status;
}

static void evict_orphan(struct ext2_inode_info* info) {
    struct ext2_super* sb = info->sb;
    const bool dir = ext2_is_dir(&info->raw);

    errno_t status = 0;
    if (ext2_has_blocks(info))
        status = ext2_truncate_blocks(info, 0);
    if (status)
        log_warn("Unable to free the blocks of inode %u (%i)\n", info->ino, status);
    // TODO: Free extended attribute blocks.
    if (info->raw.i_file_acl)
        log_warn("Leaking extended attribute block %u of inode %u\n", info->raw.i_file_acl, info->ino);

    info->raw.i_size = 0;
    info->raw.i_size_high = 0;
    // fsck uses the deletion time to tell freed inodes from orphans.
    info->raw.i_dtime = ext2_now();
    status = ext2_store(info);
    if (!status)
        status = ext2_free_inode(sb, info->ino, dir);
    if (status)
        log_warn("Unable to free inode %u (%i)\n", info->ino, status);
}

static void info_destroy(struct vmo* vmo) {
    struct ext2_inode_info* info = containerof(vmo, struct ext2_inode_info, vmo);
    struct ext2_super* sb = info->sb;

    // Lookups that found this dying entry wait for it to leave the cache.
    mutex_lock(&sb->icache_lock);
    if (radix_lookup(&sb->icache, info->ino) == info)
        radix_remove(&sb->icache, info->ino);
    condvar_broadcast(&sb->icache_cv);
    mutex_unlock(&sb->icache_lock);

    // No links and no users left, the inode can go now.
    if (info->raw.i_links_count == 0 && sb->writable) {
        evict_orphan(info);
    } else if (sb->writable) {
        errno_t status = flush_fresh(info);
        if (status)
            log_warn("Unable to clear unwritten blocks of inode %u (%i)\n", info->ino, status);
    }

    drop_fresh(info, 0);
    radix_destroy(&info->fresh);
    vfs_super_block_unref(&sb->base);
    mem_free(info, sizeof(*info));
}

static const struct vmo_pager_ops ext2_pager = {
    .get_pages = info_get_pages,
    .put_pages = info_put_pages,
    .max_cluster = 16,
    .destroy = info_destroy,
};

static errno_t new_info(
    struct ext2_super* sb,
    uint32_t ino,
    const struct ext2_inode* raw,
    struct ext2_inode_info** out
) {
    struct ext2_inode_info* info = mem_alloc(sizeof(*info), 0);
    if (!info)
        return ENOMEM;

    vmo_init(&info->vmo, &ext2_pager);
    rwlock_init(&info->lock);

    info->sb = sb;
    vfs_super_block_ref(&sb->base);
    info->ino = ino;
    info->raw = *raw;
    radix_init(&info->fresh);

    *out = info;
    return 0;
}

static void discard_info(struct ext2_inode_info* info) {
    radix_destroy(&info->fresh);
    vfs_super_block_unref(&info->sb->base);
    mem_free(info, sizeof(*info));
}

// The old encoding lives in `i_block[0]`, the new one in `i_block[1]`.
static dev_t decode_rdev(const struct ext2_inode* raw) {
    if (raw->i_block[0]) {
        const uint32_t old = raw->i_block[0];
        return dev_make((old >> 8) & 0xFF, old & 0xFF);
    }

    const uint32_t new = raw->i_block[1];
    return dev_make((new & 0xFFF00) >> 8, (new & 0xFF) | ((new >> 12) & 0xFFF00));
}

void ext2_encode_rdev(struct ext2_inode* raw, dev_t rdev) {
    const uint32_t major = dev_major(rdev);
    const uint32_t minor = dev_minor(rdev);
    // Small numbers use the old 8:8 format.
    if (major < 256 && minor < 256) {
        raw->i_block[0] = (major << 8) | minor;
    } else {
        raw->i_block[0] = 0;
        raw->i_block[1] = (minor & 0xFF) | (major << 8) | ((minor & ~0xFFU) << 12);
    }
}

static errno_t node_kind(mode_t mode, enum vfs_node_type* type, const struct vfs_node_ops** ops) {
    switch (mode & __S_IFMT) {
    case __S_IFREG:
        *type = VNODE_REGULAR;
        *ops = &ext2_regular_ops;
        return 0;
    case __S_IFDIR:
        *type = VNODE_DIRECTORY;
        *ops = &ext2_dir_ops;
        return 0;
    case __S_IFLNK:
        *type = VNODE_SYMLINK;
        *ops = &ext2_symlink_ops;
        return 0;
    case __S_IFIFO:
        *type = VNODE_FIFO;
        *ops = &ext2_special_ops;
        return 0;
    case __S_IFCHR:
        *type = VNODE_CHARDEV;
        *ops = &ext2_special_ops;
        return 0;
    case __S_IFBLK:
        *type = VNODE_BLOCKDEV;
        *ops = &ext2_special_ops;
        return 0;
    case __S_IFSOCK:
        *type = VNODE_SOCKET;
        *ops = &ext2_special_ops;
        return 0;
    default:
        return EUCLEAN;
    }
}

// Consumes the caller's reference to `info`, which the new vnode takes over.
static errno_t attach_vnode(struct ext2_inode_info* info, struct vfs_node** out) {
    struct ext2_super* sb = info->sb;

    rwlock_read_lock(&info->lock);

    enum vfs_node_type type;
    const struct vfs_node_ops* ops;
    errno_t status = node_kind(info->raw.i_mode, &type, &ops);

    struct vfs_node* node = nullptr;
    if (!status)
        status = vfs_node_new(&sb->base, type, ops, info->raw.i_mode, &node);

    if (!status) {
        node->priv = info;
        node->id = info->ino;
        if (type == VNODE_CHARDEV || type == VNODE_BLOCKDEV)
            node->rdev = decode_rdev(&info->raw);
        ext2_update_vnode(node, info);
    }

    rwlock_read_unlock(&info->lock);

    if (status) {
        vmo_unref(&info->vmo);
        return status;
    }

    // Another thread may have attached a vnode in the meantime.
    mutex_lock(&sb->icache_lock);
    struct vfs_node* existing = info->vnode;
    if (existing && refcount_inc_not_zero(&existing->rc)) {
        mutex_unlock(&sb->icache_lock);
        vfs_node_unref(node);
        *out = existing;
        return 0;
    }
    info->vnode = node;
    mutex_unlock(&sb->icache_lock);

    *out = node;
    return 0;
}

errno_t ext2_get_node(struct ext2_super* sb, uint32_t ino, struct vfs_node** out) {
    if (ino == 0 || ino > sb->inodes_count)
        return EUCLEAN;

    while (true) {
        mutex_lock(&sb->icache_lock);

        // An entry with no references is being destroyed. Wait for it to go.
        struct ext2_inode_info* info;
        while ((info = radix_lookup(&sb->icache, ino)) && !refcount_inc_not_zero(&info->vmo.rc))
            condvar_wait(&sb->icache_cv, &sb->icache_lock);

        if (info) {
            struct vfs_node* node = info->vnode;
            if (node && refcount_inc_not_zero(&node->rc)) {
                mutex_unlock(&sb->icache_lock);
                vmo_unref(&info->vmo);
                *out = node;
                return 0;
            }

            mutex_unlock(&sb->icache_lock);
            return attach_vnode(info, out);
        }

        mutex_unlock(&sb->icache_lock);

        struct ext2_inode raw;
        errno_t status = ext2_read_inode(sb, ino, &raw);
        if (status)
            return status;

        if (raw.i_links_count == 0) {
            log_warn("Reference to deleted inode %u\n", ino);
            return EUCLEAN;
        }

        status = new_info(sb, ino, &raw, &info);
        if (status)
            return status;

        // Someone else read the same inode while we didn't hold the lock.
        mutex_lock(&sb->icache_lock);
        if (radix_lookup(&sb->icache, ino)) {
            mutex_unlock(&sb->icache_lock);
            discard_info(info);
            continue;
        }

        status = radix_insert(&sb->icache, ino, info);
        mutex_unlock(&sb->icache_lock);

        if (status) {
            discard_info(info);
            return status;
        }

        return attach_vnode(info, out);
    }
}

errno_t ext2_new_node(
    struct ext2_super* sb,
    uint32_t ino,
    const struct ext2_inode* raw,
    struct ext2_inode_info** out_info,
    struct vfs_node** out_node
) {
    struct ext2_inode_info* info;
    errno_t status = new_info(sb, ino, raw, &info);
    if (status)
        return status;

    mutex_lock(&sb->icache_lock);
    // The last user of this inode number might still be tearing down its cache entry.
    while (radix_lookup(&sb->icache, ino))
        condvar_wait(&sb->icache_cv, &sb->icache_lock);
    status = radix_insert(&sb->icache, ino, info);
    mutex_unlock(&sb->icache_lock);
    if (status) {
        discard_info(info);
        return status;
    }

    status = attach_vnode(info, out_node);
    if (!status)
        *out_info = info;
    return status;
}

errno_t ext2_sync_inodes(struct ext2_super* sb) {
    errno_t result = 0;
    uint64_t next = 0;

    while (true) {
        void* found[ICACHE_BATCH];
        uint64_t indices[ICACHE_BATCH];
        struct ext2_inode_info* batch[ICACHE_BATCH];
        size_t num = 0;

        mutex_lock(&sb->icache_lock);
        const size_t count = radix_gang_lookup(&sb->icache, next, countof(found), found, indices);
        for (size_t i = 0; i < count; i++) {
            struct ext2_inode_info* info = found[i];
            // Syncing can sleep, do it outside the cache lock.
            if (refcount_inc_not_zero(&info->vmo.rc))
                batch[num++] = info;
        }
        mutex_unlock(&sb->icache_lock);
        if (count == 0)
            break;
        next = indices[count - 1] + 1;

        for (size_t i = 0; i < num; i++) {
            struct ext2_inode_info* info = batch[i];
            const errno_t status = sync_data(info);
            if (status && !result)
                result = status;
            vmo_unref(&info->vmo);
        }
    }
    return result;
}

errno_t ext2_node_sync(struct vfs_node* node) {
    struct ext2_inode_info* info = ext2_info(node);
    if (!info->sb->writable)
        return EROFS;

    rwlock_write_lock(&info->lock);
    struct ext2_inode* raw = &info->raw;
    mutex_lock(&node->lock);
    // chmod and friends only changed the vnode, copy that back into the inode.
    raw->i_mode = (raw->i_mode & __S_IFMT) | (node->mode & 07777);
    ext2_set_owner(raw, node->uid, node->gid);
    raw->i_atime = node->atime.tv_sec;
    raw->i_mtime = node->mtime.tv_sec;
    raw->i_ctime = node->ctime.tv_sec;
    mutex_unlock(&node->lock);
    errno_t status = ext2_store(info);
    rwlock_write_unlock(&info->lock);
    return status;
}

void ext2_node_destroy(struct vfs_node* node) {
    struct ext2_inode_info* info = ext2_info(node);
    struct ext2_super* sb = info->sb;

    mutex_lock(&sb->icache_lock);
    if (info->vnode == node)
        info->vnode = nullptr;
    mutex_unlock(&sb->icache_lock);

    vmo_unref(&info->vmo);
}

static errno_t ext2_regular_read(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_read) {
    struct vfs_node* node = file->vnode;

    mutex_lock(&node->lock);
    const uint64_t size = node->size;
    mutex_unlock(&node->lock);

    *out_read = 0;
    if (offset >= size)
        return 0;

    size_t progress;
    errno_t status =
        vmo_read_iter(&ext2_info(node)->vmo, offset, buffer, MIN(iovec_iter_len(buffer), size - offset), &progress);

    // A short read still succeeds.
    *out_read = progress;
    return progress > 0 ? 0 : status;
}

static errno_t ext2_regular_write(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_written) {
    struct vfs_node* node = file->vnode;
    struct ext2_inode_info* info = ext2_info(node);
    struct ext2_super* sb = info->sb;

    *out_written = 0;
    if (!sb->writable)
        return EROFS;
    if (offset >= sb->max_file_size)
        return EFBIG;

    // Writes past the size limit get cut short and don't fail outright.
    uint64_t end = offset + MIN(iovec_iter_len(buffer), sb->max_file_size - offset);
    errno_t status = 0;

    rwlock_write_lock(&info->lock);
    const uint64_t old_size = ext2_size(&info->raw);
    // Allocate all blocks up front, the page cache can't deal with running out of space later.
    for (uint64_t lblk = offset / sb->block_size; lblk * sb->block_size < end; lblk++) {
        uint32_t block;
        status = ext2_bmap(info, lblk, true, &block);
        if (status) {
            end = MAX(lblk * sb->block_size, offset);
            break;
        }
    }
    if (end > offset && end > old_size)
        ext2_set_size(info, end);
    errno_t store = ext2_store(info);
    ext2_update_vnode(node, info);
    rwlock_write_unlock(&info->lock);

    if (end == offset)
        return status;
    if (store)
        return store;

    // The copy can fault and sleep, it can't run under the inode lock.
    size_t progress = 0;
    status = vmo_write_iter(&info->vmo, offset, buffer, end - offset, &progress);

    rwlock_write_lock(&info->lock);
    // Shrink the file back if the copy came up short.
    if (offset + progress < end && end > old_size && ext2_size(&info->raw) == end) {
        const uint64_t size = MAX(old_size, offset + progress);
        ext2_set_size(info, size);
        errno_t trim = ext2_truncate_blocks(info, DIV_CEIL(size, sb->block_size));
        if (trim)
            log_warn("Unable to trim inode %u after a short write (%i)\n", info->ino, trim);
    }
    if (progress > 0)
        ext2_touch(info, true);
    store = ext2_store(info);
    ext2_update_vnode(node, info);
    rwlock_write_unlock(&info->lock);

    *out_written = progress;
    if (progress > 0)
        return 0;
    if (status)
        return status;
    return store ? store : EIO;
}

static errno_t zero_block_tail(struct ext2_inode_info* info, uint64_t size) {
    struct ext2_super* sb = info->sb;
    const size_t offset = size % sb->block_size;
    if (offset == 0)
        return 0;

    const uint64_t lblk = size / sb->block_size;
    uint32_t block;
    errno_t status = ext2_bmap(info, lblk, false, &block);
    // The rest of the last block has to be zero on disk before the file grows again.
    if (status || !block || radix_lookup(&info->fresh, lblk))
        return status;

    struct page* page;
    status = page_alloc(ALLOC_NOZERO, &page);
    if (status)
        return status;

    struct extent ext = {.sb = sb, .op = BIO_READ, .segs = &(struct bio_seg){}};
    status = extent_add(&ext, block, page_addr(page));
    if (!status)
        status = extent_flush(&ext);
    if (!status) {
        memset((uint8_t*)HHDM_PTR(page_addr(page)) + offset, 0, sb->block_size - offset);
        ext.op = BIO_WRITE;
        status = extent_add(&ext, block, page_addr(page));
        if (!status)
            status = extent_flush(&ext);
    }
    page_unhold(page);
    return status;
}

static errno_t ext2_regular_truncate(struct vfs_node* node, uint64_t length) {
    struct ext2_inode_info* info = ext2_info(node);
    struct ext2_super* sb = info->sb;
    if (!sb->writable)
        return EROFS;
    if (length > sb->max_file_size)
        return EFBIG;

    rwlock_write_lock(&info->lock);
    const uint64_t old_size = ext2_size(&info->raw);
    ext2_set_size(info, length);
    if (length != old_size)
        ext2_touch(info, true);
    errno_t status = ext2_store(info);
    ext2_update_vnode(node, info);
    rwlock_write_unlock(&info->lock);
    // Growing just changes the size and leaves a hole.
    if (status || length >= old_size)
        return status;

    // Drop cached pages first, or writeback could bring freed blocks back to life.
    vmo_truncate(&info->vmo, length);

    rwlock_write_lock(&info->lock);
    // Someone might have changed the size while the lock was dropped.
    const uint64_t size = ext2_size(&info->raw);
    status = ext2_truncate_blocks(info, DIV_CEIL(size, sb->block_size));
    if (!status)
        status = zero_block_tail(info, size);
    errno_t store = ext2_store(info);
    ext2_update_vnode(node, info);
    rwlock_write_unlock(&info->lock);
    return status ? status : store;
}

static errno_t ext2_regular_get_object(struct vfs_node* node, struct vmo** out) {
    struct vmo* obj = &ext2_info(node)->vmo;
    vmo_ref(obj);
    *out = obj;
    return 0;
}

static errno_t ext2_regular_sync(struct vfs_file* file, bool data_only) {
    struct ext2_inode_info* info = ext2_info(file->vnode);
    if (!info->sb->writable)
        return 0;
    errno_t status = sync_data(info);
    errno_t flush = buf_sync(info->sb->dev);
    return status ? status : flush;
}

static errno_t ext2_regular_mmap(
    struct vfs_file* file,
    struct vma* vma,
    uintptr_t addr,
    size_t len,
    enum prot_flags prot,
    enum map_flags flags,
    off_t offset,
    uintptr_t* out_addr
) {
    // Writes through a shared mapping would reach the disk.
    if ((flags & MAP_SHARED) && (prot & PROT_WRITE) && !ext2_info(file->vnode)->sb->writable)
        return EACCES;

    enum vma_flags vflags = (flags & MAP_SHARED) ? VMA_SHARED : 0;
    errno_t status = vma_map(vma, &ext2_info(file->vnode)->vmo, addr, len, prot, vflags, offset);
    if (status)
        return status;

    *out_addr = addr;
    return 0;
}

static const struct vfs_file_ops ext2_regular_file_ops = {
    .read = ext2_regular_read,
    .write = ext2_regular_write,
    .sync = ext2_regular_sync,
    .mmap = ext2_regular_mmap,
};

const struct vfs_node_ops ext2_regular_ops = {
    .sync = ext2_node_sync,
    .destroy = ext2_node_destroy,
    .file_ops = &ext2_regular_file_ops,
    .regular = {
        .truncate = ext2_regular_truncate,
        .get_vmo = ext2_regular_get_object,
    },
};

static errno_t ext2_symlink_read_link(struct vfs_node* node, iovec_iter_t* iter, size_t* out_read) {
    struct ext2_inode_info* info = ext2_info(node);
    struct ext2_super* sb = info->sb;

    rwlock_read_lock(&info->lock);

    const uint64_t size = ext2_size(&info->raw);
    if (size > sb->block_size) {
        rwlock_read_unlock(&info->lock);
        return EUCLEAN;
    }

    char* target = mem_alloc(size + 1, ALLOC_NOZERO);
    if (!target) {
        rwlock_read_unlock(&info->lock);
        return ENOMEM;
    }

    errno_t status = 0;
    if (!ext2_has_blocks(info)) {
        // Fast symlinks keep the target in `i_block`, which we already swapped to CPU order.
        if (size > EXT2_FAST_SYMLINK_MAX) {
            status = EUCLEAN;
        } else {
            uint32_t inline_data[EXT2_N_BLOCKS];
            for (size_t i = 0; i < EXT2_N_BLOCKS; i++)
                inline_data[i] = cpu_to_le32(info->raw.i_block[i]);
            memcpy(target, inline_data, size);
        }
    } else {
        uint32_t block;
        status = ext2_bmap(info, 0, false, &block);
        if (!status && !block)
            status = EUCLEAN;

        struct buf* buf;
        if (!status)
            status = buf_read(sb->dev, block, sb->block_size, &buf);
        if (!status) {
            memcpy(target, buf->data, size);
            buf_drop(buf);
        }
    }

    rwlock_read_unlock(&info->lock);

    if (!status)
        status = iovec_iter_copy_to(iter, target, size, out_read);

    mem_free(target, size + 1);
    return status;
}

static const struct vfs_file_ops ext2_symlink_file_ops = {};

const struct vfs_node_ops ext2_symlink_ops = {
    .sync = ext2_node_sync,
    .destroy = ext2_node_destroy,
    .file_ops = &ext2_symlink_file_ops,
    .symlink = {
        .read_link = ext2_symlink_read_link,
    },
};

const struct vfs_node_ops ext2_special_ops = {
    .sync = ext2_node_sync,
    .destroy = ext2_node_destroy,
};
