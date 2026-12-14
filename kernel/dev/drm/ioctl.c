// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "drm: " fmt

#include <core/print.h>
#include <core/utils.h>
#include <dev/drm/private.h>
#include <mem/alloc.h>
#include <mem/usercopy.h>
#include <stdcountof.h>
#include <string.h>

constexpr size_t DRM_IOCTL_STACK_SIZE = 128;
constexpr uint64_t DRM_DUMB_PREFERRED_DEPTH = 24;
constexpr uint64_t DRM_CURSOR_SIZE = 64;

enum drm_ioctl_flags : uint32_t {
    DRM_RENDER_ALLOW = 1 << 0,
};

struct drm_ioctl_desc {
    uint32_t cmd;
    errno_t (*func)(struct drm_file* file, void* data);
    enum drm_ioctl_flags flags;
};

static errno_t write_string(uint64_t ptr, size_t user_len, size_t* out_len, const char* str) {
    const size_t len = strlen(str);
    // Userspace usually calls this once without a buffer to learn the length.
    if (ptr && user_len > 0) {
        errno_t status = drm_copy_out(ptr, str, MIN(len, user_len));
        if (status)
            return status;
    }
    *out_len = len;
    return 0;
}

static errno_t drm_ioctl_version(struct drm_file* file, void* data) {
    struct drm_version* val = data;
    const struct drm_driver* driver = file->dev->driver;

    val->version_major = driver->major;
    val->version_minor = driver->minor;
    val->version_patchlevel = driver->patchlevel;

    errno_t status = write_string(val->name, val->name_len, &val->name_len, driver->name);
    if (!status)
        status = write_string(val->date, val->date_len, &val->date_len, driver->date);
    if (!status)
        status = write_string(val->desc, val->desc_len, &val->desc_len, driver->desc);
    return status;
}

static errno_t drm_ioctl_master(struct drm_file* file, void* data) {
    // Do nothing since the only client is always the master.
    return 0;
}

static errno_t drm_ioctl_get_magic(struct drm_file* file, void* data) {
    // TODO
    struct drm_auth* val = data;
    val->magic = 1;
    return 0;
}

static errno_t drm_ioctl_auth_magic(struct drm_file* file, void* data) {
    // TODO
    return 0;
}

static errno_t drm_ioctl_set_version(struct drm_file* file, void* data) {
    return 0;
}

static errno_t drm_ioctl_get_cap(struct drm_file* file, void* data) {
    struct drm_get_cap* val = data;

    // TODO: Report the PRIME cap once those ioctls exist.
    switch (val->capability) {
    case DRM_CAP_DUMB_BUFFER:
    case DRM_CAP_TIMESTAMP_MONOTONIC:
        val->value = 1;
        break;
    case DRM_CAP_DUMB_PREFERRED_DEPTH:
        val->value = DRM_DUMB_PREFERRED_DEPTH;
        break;
    case DRM_CAP_CURSOR_WIDTH:
    case DRM_CAP_CURSOR_HEIGHT:
        val->value = DRM_CURSOR_SIZE;
        break;
    case DRM_CAP_DUMB_PREFER_SHADOW:
        // Clients can draw into dumb buffers directly without a shadow copy.
        val->value = 0;
        break;
    case DRM_CAP_ASYNC_PAGE_FLIP:
    case DRM_CAP_ADDFB2_MODIFIERS:
        val->value = 0;
        break;
    default:
        return EINVAL;
    }
    return 0;
}

static errno_t drm_ioctl_set_client_cap(struct drm_file* file, void* data) {
    struct drm_set_client_cap* val = data;

    switch (val->capability) {
    case DRM_CLIENT_CAP_ATOMIC:
        atomic_store(&file->atomic_cap, val->value != 0, ATOMIC_RELAXED);
        break;
    case DRM_CLIENT_CAP_UNIVERSAL_PLANES:
        atomic_store(&file->universal_planes_cap, val->value != 0, ATOMIC_RELAXED);
        break;
    default:
        log_warn("Unknown client capability: %llu\n", (unsigned long long)val->capability);
        break;
    }
    return 0;
}

static errno_t drm_ioctl_mode_list_lessees(struct drm_file* file, void* data) {
    struct drm_mode_list_lessees* val = data;
    // Return an empty list for now since we don't support leases.
    val->count_lessees = 0;
    return 0;
}

#define DRM_IOCTL_DEF(ioctl, fn, fl) [__IOC_NUM(ioctl)] = {.cmd = (ioctl), .func = (fn), .flags = (fl)}

// TODO: Add the PRIME, GEM name, GETFB, property blob and atomic ioctls.
static const struct drm_ioctl_desc drm_ioctls[] = {
    DRM_IOCTL_DEF(DRM_IOCTL_VERSION, drm_ioctl_version, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_GET_MAGIC, drm_ioctl_get_magic, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_SET_VERSION, drm_ioctl_set_version, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_GEM_CLOSE, drm_ioctl_gem_close, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_GET_CAP, drm_ioctl_get_cap, DRM_RENDER_ALLOW),
    DRM_IOCTL_DEF(DRM_IOCTL_SET_CLIENT_CAP, drm_ioctl_set_client_cap, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_AUTH_MAGIC, drm_ioctl_auth_magic, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_SET_MASTER, drm_ioctl_master, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_DROP_MASTER, drm_ioctl_master, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETRESOURCES, drm_ioctl_mode_getresources, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETCRTC, drm_ioctl_mode_getcrtc, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETCRTC, drm_ioctl_mode_setcrtc, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CURSOR, drm_ioctl_mode_cursor, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETGAMMA, drm_ioctl_mode_setgamma, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETENCODER, drm_ioctl_mode_getencoder, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETCONNECTOR, drm_ioctl_mode_getconnector, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPROPERTY, drm_ioctl_mode_getproperty, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_SETPROPERTY, drm_ioctl_mode_setproperty, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_ADDFB, drm_ioctl_mode_addfb, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_RMFB, drm_ioctl_mode_rmfb, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_PAGE_FLIP, drm_ioctl_mode_page_flip, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_DIRTYFB, drm_ioctl_mode_dirtyfb, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CREATE_DUMB, drm_ioctl_mode_create_dumb, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_MAP_DUMB, drm_ioctl_mode_map_dumb, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_DESTROY_DUMB, drm_ioctl_mode_destroy_dumb, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPLANERESOURCES, drm_ioctl_mode_getplaneresources, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_GETPLANE, drm_ioctl_mode_getplane, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_ADDFB2, drm_ioctl_mode_addfb2, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, drm_ioctl_mode_obj_getproperties, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CURSOR2, drm_ioctl_mode_cursor2, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_LIST_LESSEES, drm_ioctl_mode_list_lessees, 0),
    DRM_IOCTL_DEF(DRM_IOCTL_MODE_CLOSEFB, drm_ioctl_mode_closefb, 0),
};

errno_t drm_file_ioctl(struct vfs_file* vfile, uintptr_t request, uintptr_t arg, uintptr_t* out_result) {
    struct drm_file* file = vfile->priv;
    const struct drm_driver* driver = file->dev->driver;
    *out_result = 0;

    const uint32_t nr = __IOC_NUM(request);
    const bool is_drm = __IOC_GROUP(request) == DRM_BASE;
    const bool is_private_ioctl = is_drm && nr >= DRM_COMMAND_BASE && nr < DRM_COMMAND_END;

    const struct drm_ioctl_desc* desc = nullptr;
    // Match the whole request because the same number with a different size is a different ioctl.
    if (is_drm && nr < countof(drm_ioctls) && drm_ioctls[nr].func && drm_ioctls[nr].cmd == request)
        desc = &drm_ioctls[nr];

    // Render nodes only get the driver's ioctls and the ones marked as safe for them.
    if (file->render && !((desc && (desc->flags & DRM_RENDER_ALLOW)) || is_private_ioctl))
        return EACCES;

    if (is_private_ioctl) {
        if (!driver->ioctl)
            return ENOTTY;
        return driver->ioctl(file, request, arg, out_result);
    }

    if (!desc) {
        log_err("Unknown ioctl %lx\n", (unsigned long)request);
        return ENOTTY;
    }

    const size_t len = __IOC_LEN(request);
    // Most ioctl structs are small and fit on the stack.
    // Only the big ones need to go on the heap.
    alignas(uint64_t) uint8_t stack_buf[DRM_IOCTL_STACK_SIZE];
    void* data = stack_buf;
    if (len > sizeof(stack_buf)) {
        data = mem_alloc(len, 0);
        if (!data)
            return ENOMEM;
    }

    errno_t status = 0;
    if (request & __IOC_IN) {
        if (!usercopy_read(data, (const __user void*)arg, len))
            status = EFAULT;
    } else {
        // Zero out-only ioctls to keep old stack contents from leaking to userspace.
        memset(data, 0, len);
    }

    if (!status)
        status = desc->func(file, data);
    if (!status && (request & __IOC_OUT) && !usercopy_write((__user void*)arg, data, len))
        status = EFAULT;

    if (data != stack_buf)
        mem_free(data, len);
    return status;
}
