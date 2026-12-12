// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "ext2: " fmt

#include <core/endian.h>
#include <core/print.h>
#include <core/utils.h>
#include <fs/ext2/ext2.h>
#include <string.h>

constexpr size_t DIRENT_HEADER = sizeof(struct ext2_dir_entry);

static size_t rec_size(size_t name_len) {
    // Directory entries are always 4-byte aligned on disk.
    return (DIRENT_HEADER + name_len + 3) & ~(size_t)3;
}

struct dir_iter {
    struct ext2_inode_info* dir;
    uint64_t lblk;       // Current logical block.
    uint64_t num_blocks; // Blocks covered by the directory size.
    uint32_t block;      // Device block of `lblk`.
    struct buf* buf;     // Held while inside a block.
    size_t next;         // Offset of the next entry.
    size_t offset;       // Offset of the last returned entry.
    size_t prev;         // Offset of the entry before it, or `SIZE_MAX`.
};

static void dir_iter_finish(struct dir_iter* it) {
    if (it->buf)
        buf_drop(it->buf);
    it->buf = nullptr;
}

static struct ext2_dir_entry* dir_iter_entry(struct dir_iter* it, size_t offset) {
    return (struct ext2_dir_entry*)((uint8_t*)it->buf->data + offset);
}

// Returns the next entry, or `nullptr` at the end. Deleted entries are returned too.
static errno_t dir_next(struct dir_iter* it, struct ext2_dir_entry** out) {
    struct ext2_super* sb = it->dir->sb;

    while (true) {
        if (!it->buf) {
            if (it->lblk >= it->num_blocks) {
                *out = nullptr;
                return 0;
            }

            errno_t status = ext2_bmap(it->dir, it->lblk, false, &it->block);
            if (status)
                return status;

            // Directories can't be sparse.
            if (!it->block) {
                log_warn("Directory inode %u has a hole at block %lu\n", it->dir->ino, it->lblk);
                return EUCLEAN;
            }

            status = buf_read(sb->dev, it->block, sb->block_size, &it->buf);
            if (status)
                return status;

            it->next = 0;
            it->prev = SIZE_MAX;
        }

        if (it->next >= sb->block_size) {
            dir_iter_finish(it);
            it->lblk++;
            continue;
        }

        // Entries must stay inside their block and point to a real inode.
        struct ext2_dir_entry* entry = dir_iter_entry(it, it->next);
        const size_t rec_len = le16_to_cpu(entry->rec_len);
        if (rec_len < DIRENT_HEADER || rec_len % 4 != 0 || it->next + rec_len > sb->block_size ||
            DIRENT_HEADER + entry->name_len > rec_len || le32_to_cpu(entry->inode) > sb->inodes_count) {
            log_warn("Directory inode %u has a corrupted entry in block %lu\n", it->dir->ino, it->lblk);
            return EUCLEAN;
        }

        if (it->next != 0)
            it->prev = it->offset;
        it->offset = it->next;
        it->next += rec_len;

        *out = entry;
        return 0;
    }
}

// An inode number of 0 marks a deleted entry.
static bool entry_is(const struct ext2_dir_entry* entry, const char* name, size_t name_len) {
    return entry->inode != 0 && entry->name_len == name_len && !memcmp(entry->name, name, name_len);
}

static bool entry_is_dot(const struct ext2_dir_entry* entry) {
    return entry_is(entry, ".", 1) || entry_is(entry, "..", 2);
}

static void dir_iter_init(struct dir_iter* it, struct ext2_inode_info* dir) {
    *it = (struct dir_iter){
        .dir = dir,
        .num_blocks = (ext2_size(&dir->raw) + dir->sb->block_size - 1) / dir->sb->block_size,
    };
}

// On success, `it` still holds the block of the found entry.
static errno_t dir_find(struct ext2_inode_info* dir, const char* name, size_t name_len, struct dir_iter* it) {
    dir_iter_init(it, dir);

    while (true) {
        struct ext2_dir_entry* entry;
        errno_t status = dir_next(it, &entry);
        if (status) {
            dir_iter_finish(it);
            return status;
        }

        if (!entry)
            return ENOENT;
        if (entry_is(entry, name, name_len))
            return 0;
    }
}

static errno_t dir_lookup_ino(struct ext2_inode_info* dir, const char* name, size_t name_len, uint32_t* out) {
    struct dir_iter it;
    errno_t status = dir_find(dir, name, name_len, &it);
    if (status)
        return status;

    *out = le32_to_cpu(dir_iter_entry(&it, it.offset)->inode);
    dir_iter_finish(&it);
    return 0;
}

static errno_t dir_is_empty(struct ext2_inode_info* dir, bool* out) {
    struct dir_iter it;
    dir_iter_init(&it, dir);
    while (true) {
        struct ext2_dir_entry* entry;
        errno_t status = dir_next(&it, &entry);
        if (status) {
            dir_iter_finish(&it);
            return status;
        }
        if (!entry) {
            *out = true;
            return 0;
        }
        if (entry->inode != 0 && !entry_is_dot(entry)) {
            dir_iter_finish(&it);
            *out = false;
            return 0;
        }
    }
}

static uint8_t file_type_of(struct ext2_super* sb, mode_t mode) {
    // Without the filetype feature that byte is part of the name length and has to stay zero.
    if (!(sb->feature_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE))
        return EXT2_FT_UNKNOWN;

    switch (mode & __S_IFMT) {
    case __S_IFREG:
        return EXT2_FT_REG_FILE;
    case __S_IFDIR:
        return EXT2_FT_DIR;
    case __S_IFCHR:
        return EXT2_FT_CHRDEV;
    case __S_IFBLK:
        return EXT2_FT_BLKDEV;
    case __S_IFIFO:
        return EXT2_FT_FIFO;
    case __S_IFSOCK:
        return EXT2_FT_SOCK;
    case __S_IFLNK:
        return EXT2_FT_SYMLINK;
    default:
        return EXT2_FT_UNKNOWN;
    }
}

static void write_entry(
    struct ext2_dir_entry* entry,
    uint32_t ino,
    size_t rec_len,
    const char* name,
    size_t name_len,
    uint8_t type
) {
    entry->inode = cpu_to_le32(ino);
    entry->rec_len = cpu_to_le16(rec_len);
    entry->name_len = name_len;
    entry->file_type = type;
    memcpy(entry->name, name, name_len);
}

static void dir_modified(struct ext2_inode_info* dir) {
    // Other drivers ignore the htree index once the flag is gone, we don't keep it up to date.
    dir->raw.i_flags &= ~EXT2_INDEX_FL;
    ext2_touch(dir, true);
}

static errno_t add_entry(struct ext2_inode_info* dir, const char* name, size_t name_len, uint32_t ino, uint8_t type) {
    struct ext2_super* sb = dir->sb;
    const size_t needed = rec_size(name_len);

    struct dir_iter it;
    dir_iter_init(&it, dir);
    bool found_slot = false;
    uint64_t slot_lblk = 0;
    size_t slot_offset = 0;
    while (true) {
        struct ext2_dir_entry* entry;
        errno_t status = dir_next(&it, &entry);
        if (status) {
            dir_iter_finish(&it);
            return status;
        }
        if (!entry)
            break;
        if (entry_is(entry, name, name_len)) {
            dir_iter_finish(&it);
            return EEXIST;
        }

        // New entries go into the slack at the end of a record.
        const size_t used = entry->inode ? rec_size(entry->name_len) : 0;
        if (!found_slot && le16_to_cpu(entry->rec_len) - used >= needed) {
            found_slot = true;
            slot_lblk = it.lblk;
            slot_offset = it.offset;
        }
    }

    errno_t status;
    if (found_slot) {
        status = ext2_bmap(dir, slot_lblk, false, &it.block);
        struct buf* buf;
        if (!status)
            status = buf_read(sb->dev, it.block, sb->block_size, &buf);
        if (status)
            return status;

        struct ext2_dir_entry* entry = (struct ext2_dir_entry*)((uint8_t*)buf->data + slot_offset);
        const size_t rec_len = le16_to_cpu(entry->rec_len);
        // Split the record and put the new entry in its unused tail.
        if (entry->inode) {
            const size_t used = rec_size(entry->name_len);
            entry->rec_len = cpu_to_le16(used);
            entry = (struct ext2_dir_entry*)((uint8_t*)entry + used);
            write_entry(entry, ino, rec_len - used, name, name_len, type);
        } else {
            write_entry(entry, ino, rec_len, name, name_len, type);
        }
        buf_mark_dirty(buf);
        buf_drop(buf);
    } else {
        // No block had room, grow the directory by one block.
        const uint64_t lblk = it.num_blocks;
        uint32_t block;
        status = ext2_bmap(dir, lblk, true, &block);
        struct buf* buf;
        if (!status)
            status = buf_get(sb->dev, block, sb->block_size, &buf);
        if (status)
            return status;

        write_entry(buf->data, ino, sb->block_size, name, name_len, type);
        buf_mark_dirty(buf);
        buf_drop(buf);
        ext2_set_size(dir, (lblk + 1) * sb->block_size);
    }

    dir_modified(dir);
    return ext2_store(dir);
}

static errno_t remove_entry(struct ext2_inode_info* dir, const char* name, size_t name_len, uint32_t expected) {
    struct dir_iter it;
    errno_t status = dir_find(dir, name, name_len, &it);
    if (status)
        return status;

    struct ext2_dir_entry* entry = dir_iter_entry(&it, it.offset);
    if (expected && le32_to_cpu(entry->inode) != expected) {
        dir_iter_finish(&it);
        return ENOENT;
    }

    // The previous entry swallows the removed one's record.
    // The first entry in a block has nothing before it and just gets marked unused.
    if (it.prev != SIZE_MAX) {
        struct ext2_dir_entry* prev = dir_iter_entry(&it, it.prev);
        prev->rec_len = cpu_to_le16(le16_to_cpu(prev->rec_len) + le16_to_cpu(entry->rec_len));
    } else {
        entry->inode = 0;
    }
    buf_mark_dirty(it.buf);
    dir_iter_finish(&it);

    dir_modified(dir);
    return ext2_store(dir);
}

static errno_t set_entry(struct ext2_inode_info* dir, const char* name, size_t name_len, uint32_t ino, uint8_t type) {
    struct dir_iter it;
    errno_t status = dir_find(dir, name, name_len, &it);
    if (status)
        return status;

    struct ext2_dir_entry* entry = dir_iter_entry(&it, it.offset);
    entry->inode = cpu_to_le32(ino);
    entry->file_type = type;
    buf_mark_dirty(it.buf);
    dir_iter_finish(&it);

    dir_modified(dir);
    return ext2_store(dir);
}

static struct ext2_inode_info* checked_info(struct ext2_super* sb, struct vfs_node* node) {
    // Nodes from another file system have their own private struct, don't cast them.
    if (!node || node->sb != &sb->base)
        return nullptr;
    return ext2_info(node);
}

static errno_t ext2_dir_lookup(struct vfs_node* node, struct vfs_path* child) {
    struct ext2_inode_info* dir = ext2_info(node);
    struct vfs_entry* entry = child->entry;

    // A removed directory has no entries left.
    rwlock_read_lock(&dir->lock);
    uint32_t ino = 0;
    errno_t status = dir->raw.i_links_count == 0 ? ENOENT : dir_lookup_ino(dir, entry->name, entry->name_len, &ino);
    rwlock_read_unlock(&dir->lock);

    if (status)
        return status;

    struct vfs_node* found;
    status = ext2_get_node(dir->sb, ino, &found);
    if (status)
        return status;

    vfs_entry_set_inode(entry, found);
    vfs_node_unref(found);
    return 0;
}

static uint8_t dirent_type(uint8_t file_type) {
    switch (file_type) {
    case EXT2_FT_REG_FILE:
        return __DT_REG;
    case EXT2_FT_DIR:
        return __DT_DIR;
    case EXT2_FT_CHRDEV:
        return __DT_CHR;
    case EXT2_FT_BLKDEV:
        return __DT_BLK;
    case EXT2_FT_FIFO:
        return __DT_FIFO;
    case EXT2_FT_SOCK:
        return __DT_SOCK;
    case EXT2_FT_SYMLINK:
        return __DT_LNK;
    default:
        return __DT_UNKNOWN;
    }
}

static errno_t ext2_dir_get_dir_entries(
    struct vfs_node* node,
    struct vfs_entry* entry,
    off_t offset,
    struct __dirent* buffer,
    size_t buffer_len,
    const struct ident* identity,
    size_t* out_count
) {
    struct ext2_inode_info* dir = ext2_info(node);
    size_t read = 0;

    // `offset` counts live entries, not bytes.
    off_t current = 0;

    rwlock_read_lock(&dir->lock);

    struct dir_iter it;
    dir_iter_init(&it, dir);

    errno_t status = 0;
    while (read < buffer_len) {
        struct ext2_dir_entry* raw;
        status = dir_next(&it, &raw);
        if (status || !raw)
            break;

        // The VFS adds `.` and `..` itself.
        if (raw->inode == 0 || entry_is_dot(raw))
            continue;
        if (current++ < offset)
            continue;

        struct __dirent* d = &buffer[read++];
        d->d_ino = le32_to_cpu(raw->inode);
        d->d_off = current;
        d->d_reclen = sizeof(*d);
        d->d_type = dirent_type(raw->file_type);
        memcpy(d->d_name, raw->name, raw->name_len);
        d->d_name[raw->name_len] = '\0';
    }

    dir_iter_finish(&it);
    rwlock_read_unlock(&dir->lock);

    *out_count = read;
    return status;
}

static errno_t create_inode(
    struct ext2_inode_info* dir,
    mode_t mode,
    const struct ident* identity,
    struct ext2_inode_info** out_info,
    struct vfs_node** out_node
) {
    struct ext2_super* sb = dir->sb;
    const bool is_dir = (mode & __S_IFMT) == __S_IFDIR;

    gid_t gid = identity->egid;
    mode_t perms = mode & 07777;
    // A setgid directory passes its group on to new entries, same as BSD and Linux.
    if (dir->raw.i_mode & __S_ISGID) {
        gid = ext2_gid(&dir->raw);
        if (is_dir)
            perms |= __S_ISGID;
    }
    // Nobody gets a setgid file for a group they aren't in.
    if ((perms & __S_ISGID) && !is_dir && !ident_is_root(identity, false) && !ident_in_group(identity, gid, false))
        perms &= ~__S_ISGID;

    uint32_t ino;
    errno_t status = ext2_alloc_inode(sb, ext2_group_of_ino(sb, dir->ino), is_dir, &ino);
    if (status)
        return status;

    const uint32_t now = ext2_now();
    struct ext2_inode raw = {
        .i_mode = (mode & __S_IFMT) | perms,
        .i_atime = now,
        .i_ctime = now,
        .i_mtime = now,
        .i_links_count = is_dir ? 2 : 1,
    };
    ext2_set_owner(&raw, identity->euid, gid);

    // The slot on disk might still hold a deleted inode's data.
    status = ext2_write_inode(sb, ino, &raw, true);
    if (!status)
        status = ext2_new_node(sb, ino, &raw, out_info, out_node);
    if (status)
        ext2_free_inode(sb, ino, is_dir);
    return status;
}

static void abandon_inode(struct ext2_inode_info* info, struct vfs_node* node) {
    // Dropping the last reference frees the never-linked inode via the orphan path.
    rwlock_write_lock(&info->lock);
    info->raw.i_links_count = 0;
    ext2_store(info);
    rwlock_write_unlock(&info->lock);
    vfs_node_unref(node);
}

typedef errno_t (*init_fn)(struct ext2_inode_info* dir, struct ext2_inode_info* info, void* ctx);

static errno_t make_entry(
    struct vfs_node* dir_node,
    struct vfs_entry* entry,
    mode_t mode,
    const struct ident* identity,
    init_fn init,
    void* ctx
) {
    struct ext2_inode_info* dir = ext2_info(dir_node);
    struct ext2_super* sb = dir->sb;
    if (!sb->writable)
        return EROFS;
    if (entry->name_len > EXT2_NAME_LEN)
        return ENAMETOOLONG;
    const bool is_dir = (mode & __S_IFMT) == __S_IFDIR;

    rwlock_write_lock(&dir->lock);
    errno_t status = 0;
    // The directory might have been removed while we waited for its lock.
    if (dir->raw.i_links_count == 0) {
        status = ENOENT;
    } else if (is_dir && dir->raw.i_links_count >= EXT2_LINK_MAX) {
        status = EMLINK;
    } else {
        uint32_t existing;
        status = dir_lookup_ino(dir, entry->name, entry->name_len, &existing);
        if (status == 0)
            status = EEXIST;
        else if (status == ENOENT)
            status = 0;
    }

    struct ext2_inode_info* info = nullptr;
    struct vfs_node* node = nullptr;
    if (!status)
        status = create_inode(dir, mode, identity, &info, &node);
    if (status) {
        rwlock_write_unlock(&dir->lock);
        return status;
    }

    rwlock_write_lock(&info->lock);
    status = init ? init(dir, info, ctx) : 0;
    if (!status)
        status = ext2_store(info);
    rwlock_write_unlock(&info->lock);

    if (!status)
        status = add_entry(dir, entry->name, entry->name_len, info->ino, file_type_of(sb, mode));
    // The new directory's `..` is another link to the parent.
    if (!status && is_dir) {
        dir->raw.i_links_count++;
        status = ext2_store(dir);
    }
    if (status) {
        rwlock_write_unlock(&dir->lock);
        abandon_inode(info, node);
        return status;
    }
    ext2_update_vnode(dir_node, dir);
    rwlock_write_unlock(&dir->lock);

    rwlock_read_lock(&info->lock);
    ext2_update_vnode(node, info);
    rwlock_read_unlock(&info->lock);
    vfs_entry_set_inode(entry, node);
    vfs_node_unref(node);
    return 0;
}

static errno_t ext2_dir_create(
    struct vfs_node* node,
    struct vfs_entry* entry,
    mode_t mode,
    const struct ident* identity
) {
    return make_entry(node, entry, __S_IFREG | (mode & 07777), identity, nullptr, nullptr);
}

static errno_t init_dir(struct ext2_inode_info* dir, struct ext2_inode_info* info, void* ctx) {
    struct ext2_super* sb = info->sb;
    uint32_t block;
    errno_t status = ext2_bmap(info, 0, true, &block);
    struct buf* buf;
    if (!status)
        status = buf_get(sb->dev, block, sb->block_size, &buf);
    if (status)
        return status;

    const uint8_t type = file_type_of(sb, __S_IFDIR);
    struct ext2_dir_entry* dot = buf->data;
    write_entry(dot, info->ino, rec_size(1), ".", 1, type);
    struct ext2_dir_entry* dotdot = (struct ext2_dir_entry*)((uint8_t*)buf->data + rec_size(1));
    // `..` takes the rest of the block, the last entry always does.
    write_entry(dotdot, dir->ino, sb->block_size - rec_size(1), "..", 2, type);
    buf_mark_dirty(buf);
    buf_drop(buf);

    ext2_set_size(info, sb->block_size);
    return 0;
}

static errno_t ext2_dir_mkdir(struct vfs_node* node, struct vfs_path* path, mode_t mode, const struct ident* identity) {
    return make_entry(node, path->entry, __S_IFDIR | (mode & 07777), identity, init_dir, nullptr);
}

struct symlink_target {
    const char* target;
    size_t len;
};

static errno_t init_symlink(struct ext2_inode_info* dir, struct ext2_inode_info* info, void* ctx) {
    struct symlink_target* link = ctx;
    struct ext2_super* sb = info->sb;

    // Short targets fit right into the block pointers, no data block needed.
    if (link->len <= EXT2_FAST_SYMLINK_MAX) {
        uint32_t inline_data[EXT2_N_BLOCKS] = {};
        memcpy(inline_data, link->target, link->len);
        for (size_t i = 0; i < EXT2_N_BLOCKS; i++)
            info->raw.i_block[i] = le32_to_cpu(inline_data[i]);
    } else {
        uint32_t block;
        errno_t status = ext2_bmap(info, 0, true, &block);
        struct buf* buf;
        if (!status)
            status = buf_get(sb->dev, block, sb->block_size, &buf);
        if (status)
            return status;
        memcpy(buf->data, link->target, link->len);
        buf_mark_dirty(buf);
        buf_drop(buf);
    }

    ext2_set_size(info, link->len);
    return 0;
}

static errno_t ext2_dir_symlink(
    struct vfs_node* node,
    struct vfs_path* path,
    const char* target,
    size_t target_len,
    const struct ident* identity
) {
    // Slow symlinks only ever use a single block.
    if (target_len >= ext2_info(node)->sb->block_size)
        return ENAMETOOLONG;
    struct symlink_target link = {.target = target, .len = target_len};
    return make_entry(node, path->entry, __S_IFLNK | 0777, identity, init_symlink, &link);
}

static errno_t init_special(struct ext2_inode_info* dir, struct ext2_inode_info* info, void* ctx) {
    ext2_encode_rdev(&info->raw, *(dev_t*)ctx);
    return 0;
}

static errno_t ext2_dir_mknod(
    struct vfs_node* node,
    struct vfs_path* path,
    mode_t mode,
    struct vfs_mknod_target* target,
    const struct ident* identity
) {
    if (!target)
        return ENODEV;

    mode_t type;
    switch (target->type) {
    case VNODE_FIFO:
        type = __S_IFIFO;
        break;
    case VNODE_SOCKET:
        type = __S_IFSOCK;
        break;
    case VNODE_CHARDEV:
        type = __S_IFCHR;
        break;
    case VNODE_BLOCKDEV:
        type = __S_IFBLK;
        break;
    default:
        return EINVAL;
    }

    // Only device nodes store a device number.
    dev_t rdev = target->rdev;
    const bool device = type == __S_IFCHR || type == __S_IFBLK;
    return make_entry(node, path->entry, type | (mode & 07777), identity, device ? init_special : nullptr, &rdev);
}

static errno_t ext2_dir_link(
    struct vfs_node* node,
    struct vfs_path* path,
    struct vfs_node* target,
    const struct ident* identity
) {
    struct ext2_inode_info* dir = ext2_info(node);
    struct ext2_super* sb = dir->sb;
    struct vfs_entry* entry = path->entry;
    if (!sb->writable)
        return EROFS;
    if (entry->name_len > EXT2_NAME_LEN)
        return ENAMETOOLONG;

    struct ext2_inode_info* info = checked_info(sb, target);
    if (!info)
        return EXDEV;

    // Directory lock first, then the lock of an inode inside it.
    rwlock_write_lock(&dir->lock);
    rwlock_write_lock(&info->lock);
    errno_t status = 0;
    if (dir->raw.i_links_count == 0 || info->raw.i_links_count == 0)
        status = ENOENT;
    else if (info->raw.i_links_count >= EXT2_LINK_MAX)
        status = EMLINK;
    if (!status)
        status = add_entry(dir, entry->name, entry->name_len, info->ino, file_type_of(sb, info->raw.i_mode));
    if (!status) {
        info->raw.i_links_count++;
        ext2_touch(info, false);
        status = ext2_store(info);
        ext2_update_vnode(target, info);
        ext2_update_vnode(node, dir);
    }
    rwlock_write_unlock(&info->lock);
    rwlock_write_unlock(&dir->lock);

    if (!status)
        vfs_entry_set_inode(entry, target);
    return status;
}

static errno_t drop_link(struct ext2_inode_info* info, struct vfs_node* node, bool dir) {
    // A removed directory loses its entry in the parent and its own `.` at once.
    if (dir)
        info->raw.i_links_count = 0;
    else if (info->raw.i_links_count > 0)
        info->raw.i_links_count--;
    ext2_touch(info, false);
    errno_t status = ext2_store(info);
    ext2_update_vnode(node, info);
    return status;
}

static errno_t remove_child(struct vfs_node* node, struct vfs_path* path, bool want_dir) {
    struct ext2_inode_info* dir = ext2_info(node);
    struct ext2_super* sb = dir->sb;
    struct vfs_entry* entry = path->entry;
    if (!sb->writable)
        return EROFS;

    struct vfs_node* victim = vfs_entry_get_inode(entry);
    struct ext2_inode_info* info = checked_info(sb, victim);
    if (!info) {
        if (victim)
            vfs_node_unref(victim);
        return ENOENT;
    }

    rwlock_write_lock(&dir->lock);
    rwlock_write_lock(&info->lock);
    const bool is_dir = ext2_is_dir(&info->raw);
    errno_t status = 0;
    if (is_dir != want_dir)
        status = want_dir ? ENOTDIR : EISDIR;
    if (!status && is_dir) {
        bool empty;
        status = dir_is_empty(info, &empty);
        if (!status && !empty)
            status = ENOTEMPTY;
    }
    if (!status)
        status = remove_entry(dir, entry->name, entry->name_len, info->ino);
    if (!status) {
        status = drop_link(info, victim, is_dir);
        // The removed directory's `..` was a link to the parent too.
        if (is_dir && dir->raw.i_links_count > 0)
            dir->raw.i_links_count--;
        errno_t store = ext2_store(dir);
        if (!status)
            status = store;
        ext2_update_vnode(node, dir);
    }
    rwlock_write_unlock(&info->lock);
    rwlock_write_unlock(&dir->lock);

    if (!status)
        vfs_entry_set_negative(entry);
    vfs_node_unref(victim);
    return status;
}

static errno_t ext2_dir_unlink(struct vfs_node* node, struct vfs_path* path, const struct ident* identity) {
    return remove_child(node, path, false);
}

static errno_t ext2_dir_rmdir(struct vfs_node* node, struct vfs_path* path, const struct ident* identity) {
    return remove_child(node, path, true);
}

static bool entry_is_ancestor(struct vfs_entry* ancestor, struct vfs_entry* entry) {
    for (struct vfs_entry* it = entry; it; it = it->parent) {
        if (it == ancestor)
            return true;
    }
    return false;
}

static errno_t check_rename(
    struct ext2_inode_info* old_dir,
    struct vfs_entry* old_entry,
    struct ext2_inode_info* new_dir,
    struct vfs_entry* new_entry,
    struct ext2_inode_info* moved,
    struct ext2_inode_info* replaced
) {
    uint32_t ino;
    errno_t status = dir_lookup_ino(old_dir, old_entry->name, old_entry->name_len, &ino);
    if (!status && ino != moved->ino)
        status = ENOENT;
    if (status)
        return status;

    status = dir_lookup_ino(new_dir, new_entry->name, new_entry->name_len, &ino);
    if (status == ENOENT && replaced)
        return ENOENT;
    if (!status && (!replaced || ino != replaced->ino))
        return EEXIST;
    if (status && status != ENOENT)
        return status;

    if (replaced && ext2_is_dir(&replaced->raw)) {
        bool empty;
        status = dir_is_empty(replaced, &empty);
        if (status)
            return status;
        if (!empty)
            return ENOTEMPTY;
    }

    const bool cross = old_dir != new_dir;
    if (ext2_is_dir(&moved->raw) && cross && !replaced && new_dir->raw.i_links_count >= EXT2_LINK_MAX)
        return EMLINK;
    if (new_entry->name_len > EXT2_NAME_LEN)
        return ENAMETOOLONG;

    return 0;
}

static errno_t do_rename(
    struct ext2_inode_info* old_dir,
    struct vfs_entry* old_entry,
    struct ext2_inode_info* new_dir,
    struct vfs_entry* new_entry,
    struct ext2_inode_info* moved,
    struct ext2_inode_info* replaced
) {
    struct ext2_super* sb = old_dir->sb;
    const bool moved_dir = ext2_is_dir(&moved->raw);
    const bool cross = old_dir != new_dir;

    errno_t status = check_rename(old_dir, old_entry, new_dir, new_entry, moved, replaced);
    if (status)
        return status;

    const uint8_t type = file_type_of(sb, moved->raw.i_mode);
    status = replaced ? set_entry(new_dir, new_entry->name, new_entry->name_len, moved->ino, type)
                      : add_entry(new_dir, new_entry->name, new_entry->name_len, moved->ino, type);
    if (status)
        return status;

    status = remove_entry(old_dir, old_entry->name, old_entry->name_len, moved->ino);
    if (status)
        return status;

    if (moved_dir && cross) {
        status = set_entry(moved, "..", 2, new_dir->ino, file_type_of(sb, __S_IFDIR));
        if (status)
            return status;
        if (old_dir->raw.i_links_count > 0)
            old_dir->raw.i_links_count--;
        new_dir->raw.i_links_count++;
    }
    if (replaced && ext2_is_dir(&replaced->raw) && new_dir->raw.i_links_count > 0)
        new_dir->raw.i_links_count--;

    ext2_touch(moved, false);
    status = ext2_store(moved);
    const errno_t old_store = ext2_store(old_dir);
    const errno_t new_store = ext2_store(new_dir);
    if (status)
        return status;
    return old_store ? old_store : new_store;
}

static errno_t ext2_dir_rename(
    struct vfs_node* node,
    struct vfs_path* path,
    struct vfs_node* target,
    struct vfs_path* target_path,
    const struct ident* identity
) {
    struct ext2_inode_info* old_dir = ext2_info(node);
    struct ext2_super* sb = old_dir->sb;
    if (!sb->writable)
        return EROFS;

    struct ext2_inode_info* new_dir = checked_info(sb, target);
    if (new_dir == nullptr)
        return EXDEV;

    struct vfs_node* moved_node = vfs_entry_get_inode(path->entry);
    struct ext2_inode_info* moved_info = checked_info(sb, moved_node);

    struct vfs_node* replaced_node = vfs_entry_get_inode(target_path->entry);
    struct ext2_inode_info* replaced_info = checked_info(sb, replaced_node);

    errno_t status = 0;
    if (moved_info == nullptr)
        status = ENOENT;
    else if (replaced_node && !replaced_info)
        status = EXDEV;
    else if (moved_info == old_dir || moved_info == new_dir || replaced_info == old_dir || replaced_info == new_dir)
        status = EINVAL;

    if (status)
        goto out;

    mutex_lock(&sb->rename_lock);

    struct ext2_inode_info* first = old_dir;
    struct ext2_inode_info* second = new_dir;
    if (old_dir != new_dir) {
        struct vfs_entry* old_parent = path->entry->parent;
        struct vfs_entry* new_parent = target_path->entry->parent;
        const bool new_under_old = entry_is_ancestor(old_parent, new_parent);
        const bool old_under_new = entry_is_ancestor(new_parent, old_parent);
        if (old_under_new || (!new_under_old && (uintptr_t)new_dir < (uintptr_t)old_dir)) {
            first = new_dir;
            second = old_dir;
        }
    }

    rwlock_write_lock(&first->lock);
    if (second != first)
        rwlock_write_lock(&second->lock);
    rwlock_write_lock(&moved_info->lock);
    if (replaced_info)
        rwlock_write_lock(&replaced_info->lock);

    if (old_dir->raw.i_links_count == 0 || new_dir->raw.i_links_count == 0)
        status = ENOENT;
    else
        status = do_rename(old_dir, path->entry, new_dir, target_path->entry, moved_info, replaced_info);
    if (!status && replaced_info)
        status = drop_link(replaced_info, replaced_node, ext2_is_dir(&replaced_info->raw));

    ext2_update_vnode(moved_node, moved_info);
    ext2_update_vnode(node, old_dir);
    ext2_update_vnode(target, new_dir);

    if (replaced_info)
        rwlock_write_unlock(&replaced_info->lock);
    rwlock_write_unlock(&moved_info->lock);
    if (second != first)
        rwlock_write_unlock(&second->lock);
    rwlock_write_unlock(&first->lock);
    mutex_unlock(&sb->rename_lock);

    if (!status) {
        vfs_entry_set_inode(target_path->entry, moved_node);
        vfs_entry_set_negative(path->entry);
        vfs_entry_replace_children(target_path->entry, path->entry);
    }

out:
    if (replaced_node)
        vfs_node_unref(replaced_node);
    if (moved_node)
        vfs_node_unref(moved_node);

    return 0;
}

static const struct vfs_file_ops ext2_dir_file_ops = {};

const struct vfs_node_ops ext2_dir_ops = {
    .sync = ext2_node_sync,
    .destroy = ext2_node_destroy,
    .file_ops = &ext2_dir_file_ops,
    .dir = {
        .lookup = ext2_dir_lookup,
        .create = ext2_dir_create,
        .mkdir = ext2_dir_mkdir,
        .symlink = ext2_dir_symlink,
        .link = ext2_dir_link,
        .unlink = ext2_dir_unlink,
        .rmdir = ext2_dir_rmdir,
        .rename = ext2_dir_rename,
        .mknod = ext2_dir_mknod,
        .get_dir_entries = ext2_dir_get_dir_entries,
    },
};
