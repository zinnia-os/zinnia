// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <core/init.h>
#include <core/print.h>
#include <dev/block/blockdev.h>
#include <fs/private.h>
#include <fs/sysfs.h>
#include <fs/vfs.h>
#include <mem/alloc.h>
#include <proc/process.h>
#include <sync/mutex.h>
#include <stdcountof.h>
#include <string.h>

static mutex_t mounts_lock;
static tailq_head(struct vfs_mount) mounts = {nullptr, &mounts.tqh_first};
static struct sys_node* mount_sys;
static uint32_t next_mount_id;

static void mount_sys_add(struct vfs_mount* mount);
static void mount_list_add(struct vfs_mount* mount);
static void mount_list_remove(struct vfs_mount* mount);

// All known and registered file systems.
static mutex_t fs_table_lock;
static vec(const struct vfs_filesystem*) fs_table;

// Super blocks of all mounted file systems. Each holds a reference.
static mutex_t supers_lock;
static vec(struct vfs_super_block*) mounted_supers;

// The global root.
static struct vfs_path vfs_root;
static bool vfs_root_set;

void vfs_set_root(struct vfs_path root) {
    assert(!vfs_root_set, "The VFS root can only be set once");
    vfs_root = vfs_path_clone(root);
    vfs_root_set = true;
    mount_list_add(root.mount);
}

struct vfs_path vfs_get_root() {
    assert(vfs_root_set, "The VFS root hasn't been set yet");
    return vfs_path_clone(vfs_root);
}

errno_t vfs_register_filesystem(const struct vfs_filesystem* fs) {
    errno_t status = 0;

    mutex_lock(&fs_table_lock);
    vec_foreach(&fs_table, i) {
        if (!strcmp(vec_elem_get(&fs_table, i)->name, fs->name)) {
            status = EEXIST;
            goto out;
        }
    }
    status = vec_push(&fs_table, fs);

out:
    mutex_unlock(&fs_table_lock);
    if (!status)
        log("vfs: Registered new file system \"%s\"\n", fs->name);
    return status;
}

// Returns a new reference to the super block of `mount`, if it has one.
static struct vfs_super_block* mount_get_super(struct vfs_mount* mount) {
    struct vfs_node* root = vfs_entry_get_inode(mount->root);
    if (!root)
        return nullptr;

    struct vfs_super_block* sb = root->sb;
    if (sb)
        vfs_super_block_ref(sb);
    vfs_node_unref(root);
    return sb;
}

errno_t vfs_mount(const char* fs_name, enum mount_flags flags, void* arg, struct vfs_mount** out) {
    const struct vfs_filesystem* fs = nullptr;

    mutex_lock(&fs_table_lock);
    vec_foreach(&fs_table, i) {
        if (!strcmp(vec_elem_get(&fs_table, i)->name, fs_name)) {
            fs = vec_elem_get(&fs_table, i);
            break;
        }
    }
    mutex_unlock(&fs_table_lock);

    if (!fs) {
        log_warn("Attempted to mount unknown file system type \"%s\"\n", fs_name);
        return ENODEV;
    }

    struct vfs_mount* mount;
    errno_t status = fs->mount(fs, flags, arg, &mount);
    if (status)
        return status;
    mount->fstype = fs->name;

    struct vfs_super_block* sb = mount_get_super(mount);
    if (sb) {
        bool known = false;
        mutex_lock(&supers_lock);
        vec_foreach(&mounted_supers, i) {
            if (vec_elem_get(&mounted_supers, i) == sb) {
                known = true;
                break;
            }
        }
        // The list takes over our reference.
        if (!known && vec_push(&mounted_supers, sb) == 0)
            sb = nullptr;
        mutex_unlock(&supers_lock);

        if (sb)
            vfs_super_block_unref(sb);
    }

    *out = mount;
    return 0;
}

errno_t vfs_unmount(struct vfs_mount* mount) {
    struct vfs_super_block* sb = mount_get_super(mount);
    if (!sb)
        return 0;

    mutex_lock(&supers_lock);
    vec_foreach(&mounted_supers, i) {
        if (vec_elem_get(&mounted_supers, i) == sb) {
            vec_swap_remove(&mounted_supers, i);
            vfs_super_block_unref(sb);
            break;
        }
    }
    mutex_unlock(&supers_lock);

    errno_t status = sb->ops && sb->ops->sync ? sb->ops->sync(sb) : 0;
    vfs_super_block_unref(sb);
    return status;
}

errno_t vfs_sync_all() {
    // Take a snapshot so we don't call into file systems while holding a lock.
    mutex_lock(&supers_lock);
    size_t count = vec_length(&mounted_supers);
    struct vfs_super_block** supers = count ? mem_alloc(count * sizeof(*supers), ALLOC_NOZERO) : nullptr;
    if (count && !supers) {
        mutex_unlock(&supers_lock);
        return ENOMEM;
    }
    for (size_t i = 0; i < count; i++) {
        supers[i] = vec_elem_get(&mounted_supers, i);
        vfs_super_block_ref(supers[i]);
    }
    mutex_unlock(&supers_lock);

    errno_t result = 0;
    for (size_t i = 0; i < count; i++) {
        struct vfs_super_block* sb = supers[i];
        if (sb->ops && sb->ops->sync) {
            errno_t status = sb->ops->sync(sb);
            if (status)
                result = status;
        }
        vfs_super_block_unref(sb);
    }

    mem_free(supers, count * sizeof(*supers));
    return result;
}

errno_t vfs_mount_new(enum mount_flags flags, struct vfs_entry* root, struct vfs_mount** out) {
    struct vfs_mount* mount = mem_alloc(sizeof(*mount), 0);
    if (!mount)
        return ENOMEM;

    refcount_init(&mount->rc);
    mount->flags = flags;
    mount->root = root;
    vfs_entry_ref(root);
    mount->has_mount_point = false;

    *out = mount;
    return 0;
}

errno_t vfs_path_mount(struct vfs_path at, struct vfs_mount* mount) {
    if (mount->has_mount_point)
        return EBUSY;

    mutex_lock(&at.entry->lock);
    errno_t status = vec_push(&at.entry->mounts, mount);
    mutex_unlock(&at.entry->lock);
    if (status)
        return status;

    vfs_mount_ref(mount);
    mount->mount_point = vfs_path_clone(at);
    mount->has_mount_point = true;
    mount_list_add(mount);
    return 0;
}

errno_t vfs_mount_set_source(struct vfs_mount* mount, const char* source) {
    const size_t len = strlen(source) + 1;
    char* copy = mem_alloc(len, 0);
    if (!copy)
        return ENOMEM;
    memcpy(copy, source, len);
    if (mount->source)
        mem_free(mount->source, strlen(mount->source) + 1);
    mount->source = copy;
    return 0;
}

errno_t vfs_path_unmount(struct vfs_path path) {
    struct vfs_mount* mount = path.mount;
    if (path.entry != mount->root || !mount->has_mount_point)
        return EINVAL;

    vfs_entry_prune(mount->root);
    mutex_lock(&mount->root->lock);
    const bool busy = !tailq_empty(&mount->root->children);
    mutex_unlock(&mount->root->lock);
    if (busy)
        return EBUSY;

    struct vfs_entry* point = mount->mount_point.entry;
    bool found = false;
    mutex_lock(&point->lock);
    vec_foreach(&point->mounts, i) {
        if (vec_elem_get(&point->mounts, i) == mount) {
            vec_remove(&point->mounts, i);
            found = true;
            break;
        }
    }
    mutex_unlock(&point->lock);
    if (!found)
        return EINVAL;

    mount_list_remove(mount);
    struct vfs_path mount_point = mount->mount_point;
    mount->mount_point = (struct vfs_path){};
    mount->has_mount_point = false;
    vfs_path_drop(mount_point);

    errno_t status = vfs_unmount(mount);
    vfs_mount_unref(mount);
    return status;
}

errno_t vfs_path_move_mount(struct vfs_path from, struct vfs_path to) {
    struct vfs_mount* mount = from.mount;

    if (from.entry != mount->root || !mount->has_mount_point)
        return EINVAL;

    // A mount can't go on top of itself or anywhere below it.
    for (struct vfs_mount* m = to.mount; m; m = m->has_mount_point ? m->mount_point.mount : nullptr) {
        if (m == mount)
            return EINVAL;
    }

    mutex_lock(&to.entry->lock);
    errno_t status = vec_push(&to.entry->mounts, mount);
    mutex_unlock(&to.entry->lock);

    if (status)
        return status;

    struct vfs_entry* point = mount->mount_point.entry;

    mutex_lock(&point->lock);
    vec_foreach(&point->mounts, i) {
        if (vec_elem_get(&point->mounts, i) == mount) {
            vec_remove(&point->mounts, i);
            break;
        }
    }
    mutex_unlock(&point->lock);

    struct vfs_path old_point = mount->mount_point;
    mount->mount_point = vfs_path_clone(to);
    vfs_path_drop(old_point);

    return 0;
}

static void mount_list_add(struct vfs_mount* mount) {
    mutex_lock(&mounts_lock);
    mount->id = next_mount_id++;
    vfs_mount_ref(mount);
    tailq_insert_tail(&mounts, mount, list_link);
    mount_sys_add(mount);
    mutex_unlock(&mounts_lock);
}

static void mount_list_remove(struct vfs_mount* mount) {
    mutex_lock(&mounts_lock);
    tailq_remove(&mounts, mount, list_link);
    struct sys_node* node = mount->sys;
    mount->sys = nullptr;
    mutex_unlock(&mounts_lock);

    if (node)
        sys_node_remove(node);
    vfs_mount_unref(mount);
}

static errno_t mount_fstype_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_string(buf, out_len, ((const struct vfs_mount*)sys_node_priv(attr))->fstype);
}

static errno_t mount_source_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_string(buf, out_len, ((const struct vfs_mount*)sys_node_priv(attr))->source);
}

static errno_t mount_target_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct vfs_mount* mount = sys_node_priv(attr);
    struct vfs_path root;
    process_root_cwd(process_current(), &root, nullptr);

    const struct vfs_path path = {.mount = mount, .entry = mount->root};
    size_t len;
    errno_t status = vfs_path_absolute(path, &root, buf, *out_len, &len);
    vfs_path_drop(root);
    if (!status)
        *out_len = len;
    return status;
}

static errno_t mount_flags_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u32(buf, ((const struct vfs_mount*)sys_node_priv(attr))->flags);
}

static errno_t mount_dev_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct vfs_super_block* sb = mount_get_super(sys_node_priv(attr));
    const uint64_t dev = sb ? sb->dev : 0;
    if (sb)
        vfs_super_block_unref(sb);

    return sys_put_u64(buf, dev);
}

static const struct sys_attr mount_attrs[] = {
    SYS_ATTR_STRING("fstype", 64, 0444, mount_fstype_get),
    SYS_ATTR_STRING("source", __PATH_MAX, 0444, mount_source_get),
    SYS_ATTR_STRING("target", __PATH_MAX, 0444, mount_target_get),
    SYS_ATTR("flags", uint32_t, 0444, mount_flags_get),
    SYS_ATTR("dev", uint64_t, 0444, mount_dev_get),
};

static void mount_sys_release(void* priv) {
    vfs_mount_unref(priv);
}

static void mount_sys_link_device(struct vfs_mount* mount) {
    struct vfs_super_block* sb = mount_get_super(mount);
    if (!sb)
        return;
    struct blockdev* dev;
    if (sb->dev && sys_blockdev_lookup(sb->dev, &dev) == 0) {
        if (dev->sys)
            sys_link_create(mount->sys, "device", dev->sys, nullptr);
        blockdev_unref(dev);
    }
    vfs_super_block_unref(sb);
}

static void mount_sys_add(struct vfs_mount* mount) {
    if (!mount_sys)
        return;

    char name[16];
    ksnprintf(name, sizeof(name), "%u", mount->id);
    errno_t status = sys_dir_create(mount_sys, name, 0555, mount, &mount->sys);
    if (status) {
        log_warn("vfs: Unable to create /sys/fs/mount/%s (%i)\n", name, status);
        return;
    }
    vfs_mount_ref(mount);
    sys_node_set_release(mount->sys, mount_sys_release);
    status = sys_attrs_create(mount->sys, mount_attrs, countof(mount_attrs), mount);
    if (status)
        log_warn("vfs: Unable to fill /sys/fs/mount/%s (%i)\n", name, status);
    mount_sys_link_device(mount);
}

[[__init]]
static void mount_sysfs_init(struct boot_info*) {
    struct sys_node* fs;
    errno_t status = sys_subsystem_create("fs", &fs);
    if (!status)
        status = sys_dir_create(fs, "mount", 0555, nullptr, &mount_sys);
    if (status) {
        log_warn("vfs: Unable to create /sys/fs/mount (%i)\n", status);
        return;
    }

    mutex_lock(&mounts_lock);
    for (struct vfs_mount* mount = tailq_first(&mounts); mount; mount = tailq_next(mount, list_link))
        mount_sys_add(mount);
    mutex_unlock(&mounts_lock);
}
INIT_TASK(mount_sysfs_stage, "fs.mount.sysfs", mount_sysfs_init);
INIT_DEPENDS(mount_sysfs_stage, sysfs_stage);
