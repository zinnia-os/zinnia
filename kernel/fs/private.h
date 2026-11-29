// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <fs/vfs.h>

struct chardev;
struct blockdev;

// Sets the global root of the VFS. Takes a new reference to `root`.
void vfs_set_root(struct vfs_path root);

// Returns true if both paths reference the same entry on the same mount.
static inline bool vfs_path_equal(struct vfs_path a, struct vfs_path b) {
    return a.mount == b.mount && a.entry == b.entry;
}

void pipe_destroy(struct pipe* pipe);
void vfs_anon_init();
errno_t vfs_fifo_open(struct vfs_node* node, struct vfs_file* file);

void vfs_entry_detach_child(struct vfs_entry* parent, struct vfs_entry* child);

struct sys_idalloc {
    uint32_t next;
    vec(uint32_t) free;
};

errno_t sys_idalloc_get(struct sys_idalloc* ids, uint32_t* out);
void sys_idalloc_put(struct sys_idalloc* ids, uint32_t id);

uint32_t sys_devnum_alloc_major();
errno_t sys_devnum_register_chr(struct chardev* dev);
void sys_devnum_unregister_chr(struct chardev* dev);
errno_t sys_devnum_register_blk(struct blockdev* dev);
void sys_devnum_unregister_blk(struct blockdev* dev);
