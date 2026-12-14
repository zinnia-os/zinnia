// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <dev/drm/drm.h>
#include <mem/usercopy.h>

struct drm_page_flip_event {
    uint32_t event_type;
    uint32_t length;
    uint64_t user_data;
    uint32_t tv_sec;
    uint32_t tv_usec;
    uint32_t sequence;
    uint32_t reserved;
};

struct drm_pending_event {
    tailq_link(struct drm_pending_event) link;
    struct drm_page_flip_event event;
};

constexpr size_t DRM_MAX_OBJECT_PROPS = 11;

struct drm_prop_value {
    uint32_t id;
    uint64_t value;
};

static inline errno_t drm_copy_out(uint64_t ptr, const void* src, size_t len) {
    return usercopy_write((__user void*)(uintptr_t)ptr, src, len) ? 0 : EFAULT;
}

static inline errno_t drm_copy_in(void* dst, uint64_t ptr, size_t len) {
    return usercopy_read(dst, (const __user void*)(uintptr_t)ptr, len) ? 0 : EFAULT;
}

errno_t drm_mode_object_add(
    struct drm_device* dev,
    struct drm_mode_object* obj,
    enum drm_mode_object_type type,
    void (*free_cb)(struct drm_mode_object* obj)
);
errno_t drm_create_standard_properties(struct drm_device* dev);
void drm_mode_objects_destroy(struct drm_device* dev);
struct drm_plane* drm_plane_find_locked(struct drm_device* dev, enum drm_plane_type type);
size_t drm_crtc_prop_values(struct drm_device* dev, struct drm_crtc* crtc, struct drm_prop_value* out);
size_t drm_connector_prop_values(struct drm_device* dev, struct drm_connector* connector, struct drm_prop_value* out);
size_t drm_plane_prop_values(struct drm_device* dev, struct drm_plane* plane, struct drm_prop_value* out);
struct drm_gem_object* drm_gem_object_by_offset(struct drm_device* dev, uint64_t offset);

errno_t drm_event_reserve(struct drm_file* file, struct drm_pending_event** out);
void drm_event_cancel(struct drm_file* file, struct drm_pending_event* event);
void drm_event_queue_flip(struct drm_file* file, struct drm_pending_event* event, uint64_t user_data);

struct drm_gem_object* drm_file_get_bo(struct drm_file* file, uint32_t handle);
bool drm_file_find_handle_locked(struct drm_file* file, struct drm_gem_object* bo, uint32_t* out_handle);
void drm_gem_handle_drop(struct drm_gem_object* bo);

struct drm_framebuffer* drm_file_framebuffer(struct drm_file* file, uint32_t id);
void drm_commit(struct drm_device* dev);
void drm_commit_modeset(struct drm_file* file);
void drm_cursor_clear(struct drm_device* dev);

size_t drm_visible_prop_values(struct drm_file* file, struct drm_prop_value* props, size_t count);
errno_t drm_write_prop_values(
    uint64_t props_ptr,
    uint64_t values_ptr,
    uint32_t* count_props,
    const struct drm_prop_value* props,
    size_t count
);

errno_t drm_file_ioctl(struct vfs_file* vfile, uintptr_t request, uintptr_t arg, uintptr_t* out_result);

errno_t drm_ioctl_gem_close(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_create_dumb(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_map_dumb(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_destroy_dumb(struct drm_file* file, void* data);

// Modesetting ioctls

errno_t drm_ioctl_mode_getresources(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_getcrtc(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_setcrtc(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_cursor(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_setgamma(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_getencoder(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_getconnector(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_setproperty(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_addfb(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_rmfb(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_closefb(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_page_flip(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_dirtyfb(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_getplaneresources(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_getplane(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_addfb2(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_cursor2(struct drm_file* file, void* data);

// Property stuff

errno_t drm_ioctl_mode_getproperty(struct drm_file* file, void* data);
errno_t drm_ioctl_mode_obj_getproperties(struct drm_file* file, void* data);
