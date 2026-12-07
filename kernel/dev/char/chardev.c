// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <dev/char/chardev.h>
#include <fs/ident.h>
#include <fs/sysfs.h>

void chardev_init(struct chardev* dev, const struct chardev_ops* ops, const struct vfs_file_ops* file_ops) {
    refcount_init(&dev->rc);
    dev->ops = ops;
    dev->file_ops = file_ops;
    dev->dev = 0;
}

void chardev_ref(struct chardev* dev) {
    refcount_inc(&dev->rc);
}

void chardev_unref(struct chardev* dev) {
    if (refcount_dec(&dev->rc) && dev->ops && dev->ops->destroy)
        dev->ops->destroy(dev);
}

errno_t chardev_open(struct chardev* dev, struct vfs_file* file) {
    file->ops = dev->file_ops;
    if (dev->ops && dev->ops->open)
        return dev->ops->open(dev, file);
    return 0;
}

errno_t devtmpfs_add_chardev(const char* name, struct chardev* dev, mode_t mode) {
    struct vfs_mknod_target target = {
        .type = VNODE_CHARDEV,
        .rdev = dev->dev,
    };

    struct vfs_path root = devtmpfs_root();
    errno_t status = vfs_mknod(root, root, name, mode, &target, ident_kernel(), nullptr);
    vfs_path_drop(root);
    return status;
}

errno_t devtmpfs_mkdir(const char* name, mode_t mode) {
    struct vfs_path root = devtmpfs_root();
    errno_t status = vfs_mkdir(root, root, name, mode, ident_kernel());
    vfs_path_drop(root);
    return status;
}

errno_t devtmpfs_remove(const char* name) {
    struct vfs_path root = devtmpfs_root();
    errno_t status = vfs_unlink(root, root, name, ident_kernel());
    vfs_path_drop(root);
    return status;
}

static struct sys_node* misc_sys;

errno_t chardev_register_misc(const char* name, struct chardev* dev, mode_t mode, struct sys_node** out) {
    const struct sys_devfile file = {.type = VNODE_CHARDEV, .mode = mode, .chr = dev};
    return sys_device_create(misc_sys, name, &file, nullptr, 0, dev, out);
}

static void misc_stage_init(struct boot_info* info) {
    errno_t status = sys_subsystem_create("misc", &misc_sys);
    assert(status == 0, "Unable to create /sys/misc (%i)", status);
}

INIT_TASK(misc_stage, "dev.char.misc", misc_stage_init);
INIT_DEPENDS(misc_stage, sysfs_stage);
