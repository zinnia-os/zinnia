// SPDX-License-Identifier: BSD-3-Clause

#include <dev/block/blockdev.h>
#include <dev/char/chardev.h>
#include <dev/char/devctl.h>
#include <fs/ident.h>
#include <fs/private.h>
#include <fs/sysfs.h>
#include <lib/assert.h>
#include <lib/atomic.h>
#include <lib/mutex.h>
#include <lib/refcount.h>
#include <lib/tailq.h>
#include <mem/alloc.h>
#include <mem/usercopy.h>
#include <string.h>

constexpr size_t SYS_MAX_DEPTH = 32;

enum sys_kind {
    SYS_KIND_DIR,
    SYS_KIND_ATTR,
    SYS_KIND_DEVFILE,
    SYS_KIND_LINK,
};

struct sys_node {
    struct refcount rc;
    enum sys_kind kind;
    _Atomic(bool) dead;
    bool notify;
    struct vfs_entry* entry;
    struct sys_node* parent;
    void* priv;
    void (*release)(void* priv);
    tailq_head(struct sys_node) children;
    tailq_link(struct sys_node) sibling;
    tailq_head(struct sys_node) incoming;
    tailq_link(struct sys_node) incoming_link;
    union {
        struct {
            uint32_t majors[2];
            struct sys_idalloc minors;
        } dir;
        const struct sys_attr* attr;
        struct {
            struct sys_node* subsystem;
            struct sys_devfile file;
            uint32_t minor;
        } devfile;
        struct {
            struct sys_node* target;
            const struct sys_link_ops* ops;
        } link;
    };
};

static struct vfs_super_block sys_sb;
static _Atomic(ino_t) next_ino = 1;

// Locks basically the whole tree.
static mutex_t sys_lock;
static struct sys_node* sys_root;
static struct sys_node* sys_kernel;

static void sys_node_ref(struct sys_node* node) {
    refcount_inc(&node->rc);
}

void sys_node_unref(struct sys_node* node) {
    if (!refcount_dec(&node->rc))
        return;

    if (node->kind == SYS_KIND_DIR)
        vec_destroy(&node->dir.minors.free);

    if (node->kind == SYS_KIND_LINK && node->link.target)
        sys_node_unref(node->link.target);

    if (node->entry)
        vfs_entry_unref(node->entry);

    if (node->parent)
        sys_node_unref(node->parent);

    if (node->release)
        node->release(node->priv);

    mem_free(node, sizeof(*node));
}

void* sys_node_priv(struct sys_node* node) {
    return node->priv;
}

void sys_node_set_release(struct sys_node* node, void (*release)(void* priv)) {
    node->release = release;
}

const struct sys_attr* sys_node_attr(struct sys_node* node) {
    return node->kind == SYS_KIND_ATTR ? node->attr : nullptr;
}

static bool node_dead(struct sys_node* node) {
    return atomic_load(&node->dead, ATOMIC_ACQUIRE);
}

static struct sys_node* node_alloc(enum sys_kind kind, void* priv) {
    struct sys_node* node = mem_alloc(sizeof(*node), 0);
    if (!node)
        return nullptr;

    refcount_init(&node->rc);
    node->kind = kind;
    node->priv = priv;
    tailq_init(&node->children);
    tailq_init(&node->incoming);
    return node;
}

// Size in bytes of a single element of an attribute.
static size_t type_width(enum sys_attr_type type) {
    switch (type) {
    case SYS_U16:
    case SYS_I16:
        return 2;
    case SYS_U32:
    case SYS_I32:
        return 4;
    case SYS_U64:
    case SYS_I64:
        return 8;
    default:
        return 1;
    }
}

// Size in bytes of the whole attribute.
static size_t attr_size(const struct sys_attr* attr) {
    return attr->count * type_width(attr->type);
}

// Turns every byte into 0 or 1.
static void normalize_bools(uint8_t* buffer, size_t length) {
    for (size_t i = 0; i < length; i++)
        buffer[i] = buffer[i] != 0;
}

static void sys_vnode_destroy(struct vfs_node* vnode) {
    sys_node_unref(vnode->priv);
}

// Like tmpfs, all sysfs nodes are already in the namecache.
// Since the kernel is the only one that can modify the contents of the sysfs,
// all of the directory ops return EPERM.

static errno_t sys_dir_lookup(struct vfs_node* node, struct vfs_path* child) {
    return ENOENT;
}

static errno_t sys_dir_mknod(
    struct vfs_node* node,
    struct vfs_path* path,
    mode_t mode,
    struct vfs_mknod_target* target,
    const struct ident* identity
) {
    return EPERM;
}

static errno_t sys_dir_symlink(
    struct vfs_node* node,
    struct vfs_path* path,
    const char* target,
    size_t target_len,
    const struct ident* identity
) {
    return EPERM;
}

static errno_t sys_dir_rmdir(struct vfs_node* node, struct vfs_path* path, const struct ident* identity) {
    return EPERM;
}

static errno_t sys_dir_rename(
    struct vfs_node* node,
    struct vfs_path* path,
    struct vfs_node* target,
    struct vfs_path* target_path,
    const struct ident* identity
) {
    return EPERM;
}

static const struct vfs_file_ops sys_empty_file_ops = {};

static const struct vfs_node_ops sys_dir_vnode_ops = {
    .destroy = sys_vnode_destroy,
    .file_ops = &sys_empty_file_ops,
    .dir = {
        .lookup = sys_dir_lookup,
        .symlink = sys_dir_symlink,
        .rmdir = sys_dir_rmdir,
        .rename = sys_dir_rename,
        .mknod = sys_dir_mknod,
        .get_dir_entries = vfs_dir_get_cached_entries,
    },
};

// Attributes

static errno_t attr_read(struct vfs_file* file, iovec_iter_t* out, uint64_t offset, ssize_t* out_read) {
    struct sys_node* node = file->vnode->priv;
    const struct sys_attr* attr = node->attr;

    if (node_dead(node))
        return ENXIO;
    if (!attr->ops->get)
        return EPERM;

    const size_t size = attr_size(attr);
    if (offset >= size) {
        *out_read = 0;
        return 0;
    }

    const size_t element_size = type_width(attr->type);
    const size_t requested = iovec_iter_len(out);

    // Work out which elements to fetch, and how big the buffer for them has to be.
    uint64_t first = 0;
    size_t count = 1;
    size_t buffer_size;

    if (attr->type == SYS_STRING) {
        buffer_size = size;
    } else if (attr->count == 1) {
        // Scalars must be read in one piece.
        if (offset != 0 || requested < element_size)
            return EINVAL;
        buffer_size = element_size;
    } else {
        // Arrays can be read starting at any element.
        if (offset % element_size != 0 || requested < element_size)
            return EINVAL;
        first = offset / element_size;
        count = MIN(requested, size - offset) / element_size;
        buffer_size = count * element_size;
    }

    uint8_t* buffer = mem_alloc(buffer_size, 0);
    if (!buffer)
        return ENOMEM;

    size_t produced = buffer_size;
    errno_t status = attr->ops->get(node, first, count, buffer, &produced);
    if (status)
        goto out;

    if (attr->type == SYS_BOOL)
        normalize_bools(buffer, buffer_size);

    const uint8_t* source = buffer;
    size_t copy_length = buffer_size;

    if (attr->type == SYS_STRING) {
        const size_t string_length = MIN(produced, buffer_size);
        copy_length = offset >= string_length ? 0 : MIN(string_length - offset, requested);
        source = buffer + offset;
    }

    size_t copied;
    status = iovec_iter_copy_to(out, source, copy_length, &copied);
    if (!status)
        *out_read = copied;

out:
    mem_free(buffer, buffer_size);
    return status;
}

static errno_t attr_write(struct vfs_file* file, iovec_iter_t* in, uint64_t offset, ssize_t* out_written) {
    struct sys_node* node = file->vnode->priv;
    const struct sys_attr* attr = node->attr;

    if (node_dead(node))
        return ENXIO;
    if (!attr->ops->set)
        return EPERM;

    const size_t element_size = type_width(attr->type);
    const size_t size = attr_size(attr);
    const size_t length = iovec_iter_len(in);

    // Work out which elements the write covers.
    uint64_t first = 0;
    size_t count = 1;

    if (attr->type == SYS_STRING) {
        // Strings are always replaced as a whole.
        if (offset != 0 || length > size)
            return EINVAL;
    } else if (attr->count == 1) {
        // Scalars must be written in one piece.
        if (offset != 0 || length != element_size)
            return EINVAL;
    } else {
        // Arrays can be written to a whole number of elements as long as they stay in bounds.
        const bool aligned = offset % element_size == 0 && length % element_size == 0;
        const bool in_bounds = offset <= size && length <= size - offset;
        if (!aligned || !in_bounds || length == 0)
            return EINVAL;
        first = offset / element_size;
        count = length / element_size;
    }

    // Empty string writes still need a buffer to point at.
    const size_t buffer_size = MAX(length, 1);
    uint8_t* buffer = mem_alloc(buffer_size, 0);
    if (!buffer)
        return ENOMEM;

    size_t copied;
    errno_t status = iovec_iter_copy_from(in, buffer, length, &copied);
    if (!status && copied != length)
        status = EFAULT;
    if (status)
        goto out;

    if (attr->type == SYS_BOOL)
        normalize_bools(buffer, length);

    status = attr->ops->set(node, first, count, buffer, length);
    if (!status)
        *out_written = length;

out:
    mem_free(buffer, buffer_size);
    return status;
}

static errno_t attr_ioctl(struct vfs_file* file, uintptr_t request, uintptr_t arg, uintptr_t* out_result) {
    struct sys_node* node = file->vnode->priv;

    // Currently the only ioctl that we define.
    // TODO: Maybe instead of an ioctl the type can be encoded in stat::st_rdev?
    if (request != SYSFS_GETTYPE)
        return ENOTTY;

    const __zn_u32 type = node->attr->type;
    if (!usercopy_write((__user void*)arg, &type, sizeof(type)))
        return EFAULT;

    *out_result = 0;
    return 0;
}

static const struct vfs_file_ops sys_attr_file_ops = {
    .read = attr_read,
    .write = attr_write,
    .ioctl = attr_ioctl,
};

static errno_t attr_open(struct vfs_node* vnode, struct vfs_file* file) {
    if (node_dead(vnode->priv))
        return ENXIO;

    file->ops = &sys_attr_file_ops;
    return 0;
}

static const struct vfs_node_ops sys_attr_vnode_ops = {
    .destroy = sys_vnode_destroy,
    .device = {
        .open = attr_open,
    },
};

// Attributes backed by a kernel variable

static errno_t var_get(struct sys_node* node, uint64_t first, size_t count, void* buffer, size_t* out_len) {
    const struct sys_attr* attr = node->attr;
    const struct sys_var* var = attr->arg;

    if (attr->type == SYS_STRING) {
        const size_t length = strnlen(var->ptr, MIN(attr_size(attr), *out_len));
        memcpy(buffer, var->ptr, length);
        *out_len = length;
        return 0;
    }

    const size_t element_size = type_width(attr->type);

    for (size_t i = 0; i < count; i++) {
        void* destination = (uint8_t*)buffer + i * element_size;
        const void* source = (const uint8_t*)var->ptr + (first + i) * element_size;

        // I know this looks a bit weird, but Clang doesn't like it when source is not marked as atomic.
        switch (element_size) {
        case 1:
            *(uint8_t*)destination = atomic_load((const _Atomic(uint8_t)*)source, ATOMIC_RELAXED);
            break;
        case 2:
            *(uint16_t*)destination = atomic_load((const _Atomic(uint16_t)*)source, ATOMIC_RELAXED);
            break;
        case 4:
            *(uint32_t*)destination = atomic_load((const _Atomic(uint32_t)*)source, ATOMIC_RELAXED);
            break;
        default:
            *(uint64_t*)destination = atomic_load((const _Atomic(uint64_t)*)source, ATOMIC_RELAXED);
            break;
        }
    }

    *out_len = count * element_size;
    return 0;
}

static errno_t var_set(struct sys_node* node, uint64_t first, size_t count, const void* buffer, size_t length) {
    const struct sys_attr* attr = node->attr;
    const struct sys_var* var = attr->arg;
    const size_t element_size = type_width(attr->type);

    if (var->validate) {
        errno_t status = var->validate(buffer, length);
        if (status)
            return status;
    }

    if (attr->type == SYS_STRING) {
        memcpy(var->ptr, buffer, length);
        memset((uint8_t*)var->ptr + length, 0, attr_size(attr) - length);
        return 0;
    }

    for (size_t i = 0; i < count; i++) {
        void* destination = (uint8_t*)var->ptr + (first + i) * element_size;
        const void* source = (const uint8_t*)buffer + i * element_size;

        switch (element_size) {
        case 1:
            atomic_store((_Atomic(uint8_t)*)destination, *(const uint8_t*)source, ATOMIC_RELAXED);
            break;
        case 2:
            atomic_store((_Atomic(uint16_t)*)destination, *(const uint16_t*)source, ATOMIC_RELAXED);
            break;
        case 4:
            atomic_store((_Atomic(uint32_t)*)destination, *(const uint32_t*)source, ATOMIC_RELAXED);
            break;
        default:
            atomic_store((_Atomic(uint64_t)*)destination, *(const uint64_t*)source, ATOMIC_RELAXED);
            break;
        }
    }

    return 0;
}

const struct sys_attr_ops sys_var_ops = {
    .get = var_get,
    .set = var_set,
};

const struct sys_attr_ops sys_var_ro_ops = {
    .get = var_get,
};

// Device files

static const struct vfs_node_ops sys_devfile_vnode_ops = {
    .destroy = sys_vnode_destroy,
};

// Links

static errno_t sys_link_read(struct vfs_node* vnode, iovec_iter_t* out, size_t* out_read) {
    struct sys_node* link = vnode->priv;

    char* path = mem_alloc(__PATH_MAX, ALLOC_NOZERO);
    if (!path)
        return ENOMEM;

    size_t path_length = 0;
    errno_t status = 0;

    // Links with ops compute their target themselves.
    if (link->link.ops) {
        if (node_dead(link))
            status = ENOENT;
        else
            status = link->link.ops->read(link, path, __PATH_MAX, &path_length);
        goto copy;
    }

    mutex_lock(&sys_lock);

    if (node_dead(link)) {
        status = ENOENT;
        goto unlock;
    }

    // Collect the directories above the link and the directories above the target.
    struct sys_node* link_ancestors[SYS_MAX_DEPTH];
    struct sys_node* target_ancestors[SYS_MAX_DEPTH];
    size_t link_depth = 0;
    size_t target_depth = 0;

    for (struct sys_node* it = link->parent; it != sys_root; it = it->parent) {
        if (link_depth == SYS_MAX_DEPTH) {
            status = ENAMETOOLONG;
            goto unlock;
        }
        link_ancestors[link_depth++] = it;
    }

    for (struct sys_node* it = link->link.target; it != sys_root; it = it->parent) {
        if (target_depth == SYS_MAX_DEPTH) {
            status = ENAMETOOLONG;
            goto unlock;
        }
        target_ancestors[target_depth++] = it;
    }

    // Count how many directories both paths share starting from the root.
    size_t shared = 0;
    while (shared < link_depth && shared < target_depth) {
        if (link_ancestors[link_depth - 1 - shared] != target_ancestors[target_depth - 1 - shared])
            break;
        shared++;
    }

    // Go up from every directory that isn't shared.
    for (size_t i = shared; i < link_depth; i++) {
        if (path_length + 3 > __PATH_MAX) {
            status = ENAMETOOLONG;
            goto unlock;
        }
        memcpy(path + path_length, "../", 3);
        path_length += 3;
    }

    // Then iterate from the shared directory down to the target.
    for (size_t i = target_depth - shared; i-- > 0;) {
        const struct vfs_entry* entry = target_ancestors[i]->entry;

        if (path_length + entry->name_len + 1 > __PATH_MAX) {
            status = ENAMETOOLONG;
            goto unlock;
        }
        memcpy(path + path_length, entry->name, entry->name_len);
        path_length += entry->name_len;
        path[path_length++] = '/';
    }

    // Drop the trailing slash.
    if (path_length == 0)
        path[path_length++] = '.';
    else
        path_length--;

unlock:
    mutex_unlock(&sys_lock);

copy:
    if (!status)
        status = iovec_iter_copy_to(out, path, path_length, out_read);

    mem_free(path, __PATH_MAX);
    return status;
}

static const struct vfs_node_ops sys_link_vnode_ops = {
    .destroy = sys_vnode_destroy,
    .file_ops = &sys_empty_file_ops,
    .symlink = {
        .read_link = sys_link_read,
    },
};

// Tree management

static errno_t node_attach(
    struct sys_node* parent,
    const char* name,
    struct sys_node* node,
    enum vfs_node_type type,
    const struct vfs_node_ops* ops,
    mode_t mode,
    dev_t rdev,
    uint64_t size
) {
    const size_t name_length = strlen(name);
    const bool reserved_name = !strcmp(name, ".") || !strcmp(name, "..");
    if (name_length == 0 || name_length > __NAME_MAX || strchr(name, '/') || reserved_name)
        return EINVAL;

    if (parent->kind != SYS_KIND_DIR)
        return ENOTDIR;
    if (node_dead(parent))
        return ENOENT;

    struct vfs_node* vnode;
    errno_t status = vfs_node_new(&sys_sb, type, ops, mode, &vnode);
    if (status)
        return status;

    vnode->id = atomic_fetch_add(&next_ino, 1, ATOMIC_RELAXED);
    vnode->rdev = rdev;
    vnode->size = size;
    vnode->priv = node;
    sys_node_ref(node);

    struct vfs_entry* parent_entry = parent->entry;
    struct vfs_entry* entry = nullptr;

    mutex_lock(&parent_entry->lock);

    // Look for an entry with this name.
    for (struct vfs_entry* it = tailq_first(&parent_entry->children); it; it = tailq_next(it, child_link)) {
        if (it->name_len == name_length && !memcmp(it->name, name, name_length)) {
            entry = it;
            break;
        }
    }

    if (entry) {
        mutex_lock(&entry->lock);
        const bool already_present = entry->state == VFS_ENTRY_PRESENT;
        mutex_unlock(&entry->lock);

        if (already_present)
            status = EEXIST;
        else
            vfs_entry_ref(entry);
    } else {
        status = vfs_entry_new(name, name_length, parent_entry, &entry);
        if (!status) {
            tailq_insert_tail(&parent_entry->children, entry, child_link);
            vfs_entry_ref(entry);
        }
    }

    if (!status)
        vfs_entry_set_inode(entry, vnode);

    mutex_unlock(&parent_entry->lock);

    if (!status) {
        node->entry = entry;
        node->parent = parent;
        sys_node_ref(parent);
        tailq_insert_tail(&parent->children, node, sibling);
    }

    vfs_node_unref(vnode);
    return status;
}

// Removes `node` and anything that points at it.
static void node_detach(struct sys_node* node) {
    if (node_dead(node))
        return;

    struct sys_node* child;
    while ((child = tailq_first(&node->children)))
        node_detach(child);
    while ((child = tailq_first(&node->incoming)))
        node_detach(child);

    atomic_store(&node->dead, true, ATOMIC_RELEASE);

    if (node->kind == SYS_KIND_LINK) {
        if (node->link.target)
            tailq_remove(&node->link.target->incoming, node, incoming_link);
    } else if (node->kind == SYS_KIND_DEVFILE) {
        // Make the device number unreachable and give it back to the subsystem.
        if (node->devfile.file.type == VNODE_BLOCKDEV)
            sys_devnum_unregister_blk(node->devfile.file.blk);
        else
            sys_devnum_unregister_chr(node->devfile.file.chr);

        sys_idalloc_put(&node->devfile.subsystem->dir.minors, node->devfile.minor);
    }

    if (node->notify)
        devctl_notify_destroy(node->parent->entry->name, node->entry->name);

    vfs_entry_set_negative(node->entry);
    vfs_entry_detach_child(node->parent->entry, node->entry);
    tailq_remove(&node->parent->children, node, sibling);

    sys_node_unref(node);
}

static errno_t finish_create(errno_t status, struct sys_node* node, struct sys_node** out) {
    if (status) {
        sys_node_unref(node);
        return status;
    }

    if (out) {
        sys_node_ref(node);
        *out = node;
    }
    return 0;
}

static errno_t dir_create_locked(
    struct sys_node* parent,
    const char* name,
    mode_t mode,
    void* priv,
    struct sys_node** out
) {
    struct sys_node* node = node_alloc(SYS_KIND_DIR, priv);
    if (!node)
        return ENOMEM;

    errno_t status = node_attach(parent, name, node, VNODE_DIRECTORY, &sys_dir_vnode_ops, mode, 0, 0);
    return finish_create(status, node, out);
}

static errno_t attr_create_locked(
    struct sys_node* parent,
    const struct sys_attr* attr,
    void* priv,
    struct sys_node** out
) {
    if (!attr->ops || attr->count == 0)
        return EINVAL;

    struct sys_node* node = node_alloc(SYS_KIND_ATTR, priv);
    if (!node)
        return ENOMEM;
    node->attr = attr;

    // Attributes without a setter are never writable.
    const mode_t mode = attr->ops->set ? attr->mode : attr->mode & ~0222;

    errno_t status =
        node_attach(parent, attr->name, node, VNODE_CHARDEV, &sys_attr_vnode_ops, mode, 0, attr_size(attr));
    return finish_create(status, node, out);
}

static errno_t devfile_create_locked(struct sys_node* parent, const char* name, const struct sys_devfile* file) {
    if (parent == sys_root)
        return EINVAL;
    if (file->type != VNODE_CHARDEV && file->type != VNODE_BLOCKDEV)
        return EINVAL;

    // Use the topmost subsystem of this device.
    struct sys_node* subsystem = parent;
    while (subsystem->parent != sys_root)
        subsystem = subsystem->parent;

    const bool is_block = file->type == VNODE_BLOCKDEV;
    if (!subsystem->dir.majors[is_block])
        subsystem->dir.majors[is_block] = sys_devnum_alloc_major();

    uint32_t minor;
    errno_t status = sys_idalloc_get(&subsystem->dir.minors, &minor);
    if (status)
        return status;

    const dev_t devnum = dev_make(subsystem->dir.majors[is_block], minor);

    if (is_block) {
        file->blk->dev = devnum;
        status = sys_devnum_register_blk(file->blk);
    } else {
        file->chr->dev = devnum;
        status = sys_devnum_register_chr(file->chr);
    }

    if (status) {
        sys_idalloc_put(&subsystem->dir.minors, minor);
        return status;
    }

    struct sys_node* node = node_alloc(SYS_KIND_DEVFILE, nullptr);
    if (node) {
        node->devfile.subsystem = subsystem;
        node->devfile.file = *file;
        node->devfile.minor = minor;
        status = node_attach(parent, name, node, file->type, &sys_devfile_vnode_ops, file->mode, devnum, 0);
    } else {
        status = ENOMEM;
    }

    if (status) {
        // Undo the registration from above.
        if (is_block)
            sys_devnum_unregister_blk(file->blk);
        else
            sys_devnum_unregister_chr(file->chr);

        sys_idalloc_put(&subsystem->dir.minors, minor);

        if (node)
            sys_node_unref(node);
        return status;
    }

    return finish_create(0, node, nullptr);
}

errno_t sys_subsystem_create(const char* name, struct sys_node** out) {
    mutex_lock(&sys_lock);
    errno_t status = dir_create_locked(sys_root, name, 0755, nullptr, out);
    mutex_unlock(&sys_lock);
    return status;
}

struct sys_node* sys_kernel_node() {
    return sys_kernel;
}

errno_t sys_dir_create(struct sys_node* parent, const char* name, mode_t mode, void* priv, struct sys_node** out) {
    mutex_lock(&sys_lock);
    errno_t status = dir_create_locked(parent, name, mode, priv, out);
    mutex_unlock(&sys_lock);
    return status;
}

errno_t sys_attr_create(struct sys_node* parent, const struct sys_attr* attr, void* priv, struct sys_node** out) {
    mutex_lock(&sys_lock);
    errno_t status = attr_create_locked(parent, attr, priv, out);
    mutex_unlock(&sys_lock);
    return status;
}

errno_t sys_attrs_create(struct sys_node* parent, const struct sys_attr* attrs, size_t count, void* priv) {
    errno_t status = 0;

    mutex_lock(&sys_lock);
    for (size_t i = 0; i < count && !status; i++)
        status = attr_create_locked(parent, &attrs[i], priv, nullptr);
    mutex_unlock(&sys_lock);

    return status;
}

errno_t sys_devfile_create(struct sys_node* parent, const char* name, const struct sys_devfile* file) {
    mutex_lock(&sys_lock);
    errno_t status = devfile_create_locked(parent, name, file);
    mutex_unlock(&sys_lock);
    return status;
}

errno_t sys_link_create(struct sys_node* parent, const char* name, struct sys_node* target, struct sys_node** out) {
    struct sys_node* node = node_alloc(SYS_KIND_LINK, nullptr);
    if (!node)
        return ENOMEM;

    mutex_lock(&sys_lock);

    errno_t status = 0;
    if (node_dead(target) || target == sys_root)
        status = ENOENT;

    if (!status)
        status = node_attach(parent, name, node, VNODE_SYMLINK, &sys_link_vnode_ops, 0777, 0, 0);

    // We need to keep track of the target, so that removing the target also removes the link.
    if (!status) {
        sys_node_ref(target);
        node->link.target = target;
        tailq_insert_tail(&target->incoming, node, incoming_link);
    }

    mutex_unlock(&sys_lock);
    return finish_create(status, node, out);
}

errno_t sys_symlink_create(
    struct sys_node* parent,
    const char* name,
    const struct sys_link_ops* ops,
    void* priv,
    struct sys_node** out
) {
    struct sys_node* node = node_alloc(SYS_KIND_LINK, priv);
    if (!node)
        return ENOMEM;
    node->link.ops = ops;

    mutex_lock(&sys_lock);
    errno_t status = node_attach(parent, name, node, VNODE_SYMLINK, &sys_link_vnode_ops, 0777, 0, 0);
    mutex_unlock(&sys_lock);

    return finish_create(status, node, out);
}

errno_t sys_device_create(
    struct sys_node* subsystem,
    const char* name,
    const struct sys_devfile* file,
    const struct sys_attr* attrs,
    size_t count,
    void* priv,
    struct sys_node** out
) {
    struct sys_node* node;

    mutex_lock(&sys_lock);

    errno_t status = dir_create_locked(subsystem, name, 0755, priv, &node);
    if (status) {
        mutex_unlock(&sys_lock);
        return status;
    }

    // Fill the device directory with its "dev" file and attributes.
    if (file)
        status = devfile_create_locked(node, "dev", file);

    for (size_t i = 0; i < count && !status; i++)
        status = attr_create_locked(node, &attrs[i], priv, nullptr);

    // Tell userspace about the device only once it's complete.
    if (status) {
        node_detach(node);
    } else {
        node->notify = true;
        devctl_notify_create(subsystem->entry->name, name);
    }

    mutex_unlock(&sys_lock);

    if (status || !out)
        sys_node_unref(node);
    else
        *out = node;
    return status;
}

void sys_node_remove(struct sys_node* node) {
    mutex_lock(&sys_lock);
    node_detach(node);
    mutex_unlock(&sys_lock);

    sys_node_unref(node);
}

// File system

static errno_t sys_super_sync(struct vfs_super_block* sb) {
    return 0;
}

static errno_t sys_super_statvfs(struct vfs_super_block* sb, struct __statvfs* out) {
    memset(out, 0, sizeof(*out));
    out->f_namemax = __NAME_MAX;
    return 0;
}

static const struct vfs_super_block_ops sys_super_ops = {
    .sync = sys_super_sync,
    .statvfs = sys_super_statvfs,
};

// There is only one sysfs.
static errno_t sysfs_mount(const struct vfs_filesystem* fs, enum mount_flags flags, void* arg, struct vfs_mount** out) {
    return vfs_mount_new(flags, sys_root->entry, out);
}

static const struct vfs_filesystem sysfs = {
    .name = "sysfs",
    .mount = sysfs_mount,
};

static void sysfs_stage_init(struct boot_info* info) {
    errno_t status = vfs_super_block_init(&sys_sb, &sys_super_ops, 0);
    assert(status == 0, "Unable to set up the sysfs super block (%i)", status);

    sys_root = node_alloc(SYS_KIND_DIR, nullptr);
    assert(sys_root != nullptr, "Unable to allocate the sysfs root");

    struct vfs_node* root_vnode;
    status = vfs_node_new(&sys_sb, VNODE_DIRECTORY, &sys_dir_vnode_ops, 0755, &root_vnode);
    assert(status == 0, "Unable to create the sysfs root inode (%i)", status);

    root_vnode->id = atomic_fetch_add(&next_ino, 1, ATOMIC_RELAXED);
    root_vnode->priv = sys_root;
    sys_node_ref(sys_root);

    status = vfs_entry_new("", 0, nullptr, &sys_root->entry);
    assert(status == 0, "Unable to create the sysfs root entry (%i)", status);

    vfs_entry_set_inode(sys_root->entry, root_vnode);
    vfs_node_unref(root_vnode);

    status = vfs_register_filesystem(&sysfs);
    assert(status == 0, "Unable to register sysfs (%i)", status);

    status = sys_subsystem_create("kernel", &sys_kernel);
    assert(status == 0, "Unable to create /sys/kernel (%i)", status);
}

INIT_TASK(sysfs_stage, "fs.sysfs", sysfs_stage_init);
INIT_DEPENDS(sysfs_stage, vfs_stage);

static void sysfs_mount_stage_init(struct boot_info* info) {
    struct vfs_path root = vfs_get_root();

    errno_t status = vfs_mkdir(root, root, "/sys", 0755, ident_kernel());
    assert(status == 0 || status == EEXIST, "Unable to create /sys (%i)", status);

    struct vfs_path target;
    status = vfs_path_lookup(root, root, "/sys", ident_kernel(), VFS_LOOKUP_MUST_EXIST, &target);
    vfs_path_drop(root);
    assert(status == 0, "Unable to look up /sys (%i)", status);

    struct vfs_mount* mount;
    status = vfs_mount("sysfs", 0, nullptr, &mount);
    assert(status == 0, "Unable to mount sysfs (%i)", status);

    status = vfs_path_mount(target, mount);
    assert(status == 0, "Unable to mount sysfs on /sys (%i)", status);

    vfs_mount_unref(mount);
    vfs_path_drop(target);
}

INIT_TASK(sysfs_mount_stage, "fs.sysfs.mount", sysfs_mount_stage_init);
INIT_DEPENDS(sysfs_mount_stage, sysfs_stage);
