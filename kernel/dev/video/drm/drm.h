// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/atomic.h>
#include <core/errno.h>
#include <core/initgraph.h>
#include <dev/char/chardev.h>
#include <sync/mutex.h>
#include <stddef.h>
#include <stdint.h>
#include <zinnia/drm.h>

struct drm_device;
struct drm_file;

struct drm_driver {
    const char* name;
    const char* desc;
    const char* date;
    int32_t major;
    int32_t minor;
    int32_t patchlevel;

    // TODO: Add the dumb buffer, framebuffer, commit and cursor hooks.

    errno_t (*open)(struct drm_file* file);

    void (*postclose)(struct drm_file* file);

    // Handles an ioctl in the driver range.
    errno_t (*ioctl)(struct drm_file* file, uint32_t request, uintptr_t arg, uintptr_t* out_result);
};

struct sys_node;

struct drm_device {
    const struct drm_driver* driver;
    void* priv;
    mutex_t lock;

    // TODO: Add the mode objects, properties and buffer bookkeeping.

    uint32_t index;
    struct chardev card;
    struct chardev render;
    struct sys_node* parent;
};

struct drm_file {
    struct drm_device* dev;
    bool render;
    _Atomic(bool) atomic_cap;
    _Atomic(bool) universal_planes_cap;
    // Private driver data.
    void* driver_priv;
};

errno_t drm_dev_alloc(const struct drm_driver* driver, void* priv, struct drm_device** out);
errno_t drm_dev_register(struct drm_device* dev);

struct drm_mode_modeinfo drm_mode_synthesize_preferred(uint32_t width, uint32_t height);
extern const struct drm_mode_modeinfo drm_dmt_modes[88];

INIT_EXTERN(drm_stage);
