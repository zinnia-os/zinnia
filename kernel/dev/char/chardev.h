// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/errno.h>
#include <core/initgraph.h>
#include <core/refcount.h>
#include <core/types.h>
#include <fs/vfs.h>
#include <stdint.h>

static inline dev_t dev_make(uint32_t major, uint32_t minor) {
    return (minor & 0xFF) | ((major & 0xFFF) << 8) | ((dev_t)(minor & ~0xFFU) << 12) | ((dev_t)(major & ~0xFFFU) << 32);
}

static inline uint32_t dev_major(dev_t dev) {
    return ((dev >> 8) & 0xFFF) | ((dev >> 32) & ~0xFFFU);
}

static inline uint32_t dev_minor(dev_t dev) {
    return (dev & 0xFF) | ((dev >> 12) & ~0xFFU);
}

struct chardev;

struct chardev_ops {
    errno_t (*open)(struct chardev* dev, struct vfs_file* file);
    void (*destroy)(struct chardev* dev);
};

struct chardev {
    struct refcount rc;
    const struct chardev_ops* ops;
    const struct vfs_file_ops* file_ops;
    dev_t dev;
};

void chardev_init(struct chardev* dev, const struct chardev_ops* ops, const struct vfs_file_ops* file_ops);
void chardev_ref(struct chardev* dev);
void chardev_unref(struct chardev* dev);
errno_t chardev_open(struct chardev* dev, struct vfs_file* file);

struct sys_node;

// Exposes `dev` as `/sys/misc/<name>/dev`.
errno_t chardev_register_misc(const char* name, struct chardev* dev, mode_t mode, struct sys_node** out);

INIT_EXTERN(misc_stage);

struct vfs_path devtmpfs_root();
errno_t devtmpfs_add_chardev(const char* name, struct chardev* dev, mode_t mode);
errno_t devtmpfs_mkdir(const char* name, mode_t mode);
errno_t devtmpfs_remove(const char* name);

INIT_EXTERN(devtmpfs_stage);
