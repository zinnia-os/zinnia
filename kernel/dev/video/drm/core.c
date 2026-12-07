// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "drm: " fmt

#include <core/assert.h>
#include <core/print.h>
#include <core/utils.h>
#include <dev/video/drm/private.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>

static _Atomic(uint32_t) card_counter;

static void drm_file_release(struct vfs_file* vfile) {
    struct drm_file* file = vfile->priv;
    struct drm_device* dev = file->dev;

    // TODO: Drop the file's events, buffer handles and framebuffers.

    if (dev->driver->postclose)
        dev->driver->postclose(file);

    mem_free(file, sizeof(*file));
}

// TODO: Add read and poll for events, and mmap for buffers.
static const struct vfs_file_ops drm_file_ops = {
    .ioctl = drm_file_ioctl,
    .release = drm_file_release,
};

static errno_t drm_chardev_open(struct drm_device* dev, bool render, struct vfs_file* vfile) {
    struct drm_file* file = mem_alloc(sizeof(*file), 0);
    if (!file)
        return ENOMEM;
    file->dev = dev;
    file->render = render;

    if (dev->driver->open) {
        errno_t status = dev->driver->open(file);
        if (status) {
            mem_free(file, sizeof(*file));
            return status;
        }
    }

    vfile->priv = file;
    vfs_stream_open(vfile);
    return 0;
}

static errno_t drm_card_open(struct chardev* chardev, struct vfs_file* vfile) {
    return drm_chardev_open(containerof(chardev, struct drm_device, card), false, vfile);
}

static errno_t drm_render_open(struct chardev* chardev, struct vfs_file* vfile) {
    return drm_chardev_open(containerof(chardev, struct drm_device, render), true, vfile);
}

static const struct chardev_ops drm_card_ops = {
    .open = drm_card_open,
};

static const struct chardev_ops drm_render_ops = {
    .open = drm_render_open,
};

errno_t drm_dev_alloc(const struct drm_driver* driver, void* priv, struct drm_device** out) {
    struct drm_device* dev = mem_alloc(sizeof(*dev), 0);
    if (!dev)
        return ENOMEM;
    dev->driver = driver;
    dev->priv = priv;
    mutex_init(&dev->lock);

    // TODO: Set up the mode object table and the standard properties.

    *out = dev;
    return 0;
}

static struct sys_node* drm_sys;

static errno_t drm_node_register(struct drm_device* dev, const char* name, struct chardev* chr, mode_t mode) {
    const struct sys_devfile file = {.type = VNODE_CHARDEV, .mode = mode, .chr = chr};
    struct sys_node* node;
    errno_t status = sys_device_create(drm_sys, name, &file, nullptr, 0, dev, &node);
    if (status)
        return status;

    if (dev->parent)
        status = sys_link_create(node, "device", dev->parent, nullptr);
    if (status)
        sys_node_remove(node);
    else
        sys_node_unref(node);
    return status;
}

errno_t drm_dev_register(struct drm_device* dev) {
    dev->index = atomic_fetch_add(&card_counter, 1, ATOMIC_SEQ_CST);
    log("Registering new DRM card %u (%s)\n", dev->index, dev->driver->name);

    chardev_init(&dev->card, &drm_card_ops, &drm_file_ops);
    chardev_init(&dev->render, &drm_render_ops, &drm_file_ops);

    char name[32];
    ksnprintf(name, sizeof(name), "card%u", dev->index);
    errno_t status = drm_node_register(dev, name, &dev->card, 0660);
    if (status)
        return status;

    // Render nodes only allow buffer work.
    // There's nothing dangerous about letting anyone open them.
    ksnprintf(name, sizeof(name), "render%u", dev->index);
    return drm_node_register(dev, name, &dev->render, 0666);
}

static void drm_stage_init(struct boot_info* info) {
    errno_t status = sys_subsystem_create("drm", &drm_sys);
    assert(status == 0, "Unable to create /sys/drm (%i)", status);
}

INIT_TASK(drm_stage, "dev.video.drm", drm_stage_init);
INIT_DEPENDS(drm_stage, sysfs_stage);
