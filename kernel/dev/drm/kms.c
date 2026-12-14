// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "drm: " fmt

#include <core/print.h>
#include <dev/drm/private.h>
#include <dev/tty/vt.h>

constexpr uint32_t DRM_MAX_FB_SIZE = 8192;

struct drm_framebuffer* drm_file_framebuffer(struct drm_file* file, uint32_t id) {
    struct drm_framebuffer* fb = nullptr;

    mutex_lock(&file->lock);
    vec_foreach(&file->framebuffers, i) {
        if (vec_elem_get(&file->framebuffers, i)->base.id == id) {
            fb = vec_elem_get(&file->framebuffers, i);
            drm_framebuffer_ref(fb);
            break;
        }
    }
    mutex_unlock(&file->lock);

    return fb;
}

static bool plane_visible(struct drm_file* file, struct drm_plane* plane) {
    // Hide primary and cursor planes from clients that didn't ask for them.
    return atomic_load(&file->atomic_cap, ATOMIC_RELAXED) || atomic_load(&file->universal_planes_cap, ATOMIC_RELAXED) ||
        plane->plane_type == DRM_PLANE_TYPE_OVERLAY;
}

static void set_active_fb(struct drm_file* file, uint32_t crtc_id, struct drm_framebuffer* fb) {
    if (fb)
        drm_framebuffer_ref(fb);

    mutex_lock(&file->lock);
    struct drm_framebuffer* old = file->active_fb;
    file->active_crtc_id = crtc_id;
    file->active_fb = fb;
    mutex_unlock(&file->lock);

    if (old)
        drm_framebuffer_unref(old);
}

static void clear_active_fb_if(struct drm_file* file, uint32_t fb_id) {
    mutex_lock(&file->lock);
    struct drm_framebuffer* old = nullptr;
    if (file->active_fb && file->active_fb->base.id == fb_id) {
        old = file->active_fb;
        file->active_fb = nullptr;
    }
    mutex_unlock(&file->lock);

    if (old)
        drm_framebuffer_unref(old);
}

static void set_primary_fb(struct drm_file* file, uint32_t crtc_id, struct drm_framebuffer* fb) {
    struct drm_device* dev = file->dev;
    struct drm_framebuffer* old = nullptr;

    if (fb)
        drm_framebuffer_ref(fb);

    mutex_lock(&dev->lock);
    struct drm_plane* primary = drm_plane_find_locked(dev, DRM_PLANE_TYPE_PRIMARY);
    if (primary) {
        old = primary->state.fb;
        primary->state.fb = fb;
        primary->state.crtc_id = crtc_id;
    } else {
        // Drop the reference we just took if there's no primary plane to hold it.
        old = fb;
    }
    mutex_unlock(&dev->lock);

    if (old)
        drm_framebuffer_unref(old);
}

void drm_commit(struct drm_device* dev) {
    if (dev->driver->commit)
        dev->driver->commit(dev);
}

void drm_commit_modeset(struct drm_file* file) {
    struct drm_device* dev = file->dev;

    // Take the screen away from the console on the first modeset.
    mutex_lock(&dev->lock);
    const bool suspend = !dev->console_suspended;
    dev->console_suspended = true;
    mutex_unlock(&dev->lock);

    if (suspend)
        vt_suspend();

    drm_commit(dev);
}

// Userspace calls once for the counts and again with arrays that fit.
#define write_object_ids(ptr, count, objs) \
    ({ \
        errno_t __status = 0; \
        if ((ptr) && *(count) >= vec_length(objs)) { \
            vec_foreach(objs, __i) { \
                const uint32_t __id = vec_elem_get(objs, __i)->base.id; \
                __status = drm_copy_out((ptr) + __i * sizeof(__id), &__id, sizeof(__id)); \
                if (__status) \
                    break; \
            } \
        } \
        *(count) = vec_length(objs); \
        __status; \
    })

errno_t drm_ioctl_mode_getresources(struct drm_file* file, void* data) {
    struct drm_mode_card_res* val = data;
    struct drm_device* dev = file->dev;

    mutex_lock(&dev->lock);
    errno_t status = write_object_ids(val->crtc_id_ptr, &val->count_crtcs, &dev->crtcs);
    if (!status)
        status = write_object_ids(val->encoder_id_ptr, &val->count_encoders, &dev->encoders);
    if (!status)
        status = write_object_ids(val->fb_id_ptr, &val->count_fbs, &dev->framebuffers);
    if (!status)
        status = write_object_ids(val->connector_id_ptr, &val->count_connectors, &dev->connectors);
    mutex_unlock(&dev->lock);

    val->min_width = 1;
    val->max_width = DRM_MAX_FB_SIZE;
    val->min_height = 1;
    val->max_height = DRM_MAX_FB_SIZE;

    return status;
}

errno_t drm_ioctl_mode_getconnector(struct drm_file* file, void* data) {
    struct drm_mode_get_connector* val = data;
    struct drm_device* dev = file->dev;

    struct drm_mode_object* obj = drm_mode_object_find(dev, val->connector_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!obj)
        return EINVAL;

    struct drm_connector* connector = containerof(obj, struct drm_connector, base);

    errno_t status = 0;
    struct drm_prop_value props[DRM_MAX_OBJECT_PROPS];

    mutex_lock(&dev->lock);

    val->connection = connector->state;
    val->connector_type = connector->connector_type;
    val->connector_type_id = connector->connector_type_id;
    // Report the first possible encoder since we don't track the active one.
    val->encoder_id =
        vec_is_empty(&connector->possible_encoders) ? 0 : vec_elem_get(&connector->possible_encoders, 0)->base.id;

    if (val->modes_ptr && val->count_modes >= vec_length(&connector->modes)) {
        vec_foreach(&connector->modes, i) {
            const struct drm_mode_modeinfo* mode = &vec_elem_get(&connector->modes, i);
            status = drm_copy_out(val->modes_ptr + i * sizeof(*mode), mode, sizeof(*mode));
            if (status)
                goto out;
        }
    }
    val->count_modes = vec_length(&connector->modes);

    status = write_object_ids(val->encoders_ptr, &val->count_encoders, &connector->possible_encoders);
    if (status)
        goto out;

    size_t count = drm_connector_prop_values(dev, connector, props);
    mutex_unlock(&dev->lock);

    count = drm_visible_prop_values(file, props, count);
    status = drm_write_prop_values(val->props_ptr, val->prop_values_ptr, &val->count_props, props, count);

    val->mm_width = 0;
    val->mm_height = 0;
    val->subpixel = 0;

    drm_mode_object_unref(obj);
    return status;

out:
    mutex_unlock(&dev->lock);
    drm_mode_object_unref(obj);
    return status;
}

static uint32_t crtc_mask_locked(struct drm_device* dev, const struct drm_crtc* const* crtcs, size_t count) {
    uint32_t mask = 0;
    for (size_t i = 0; i < count; i++) {
        vec_foreach(&dev->crtcs, idx) {
            if (vec_elem_get(&dev->crtcs, idx) == crtcs[i])
                mask |= 1U << idx;
        }
    }

    return mask;
}

errno_t drm_ioctl_mode_getencoder(struct drm_file* file, void* data) {
    struct drm_mode_get_encoder* val = data;
    struct drm_device* dev = file->dev;

    struct drm_mode_object* obj = drm_mode_object_find(dev, val->encoder_id, DRM_MODE_OBJECT_ENCODER);
    if (!obj)
        return EINVAL;

    struct drm_encoder* encoder = containerof(obj, struct drm_encoder, base);

    val->crtc_id = encoder->active_crtc->base.id;

    mutex_lock(&dev->lock);
    val->possible_crtcs = crtc_mask_locked(
        dev,
        (const struct drm_crtc* const*)encoder->possible_crtcs.data,
        vec_length(&encoder->possible_crtcs)
    );
    mutex_unlock(&dev->lock);

    return 0;
}

errno_t drm_ioctl_mode_getplane(struct drm_file* file, void* data) {
    struct drm_mode_get_plane* val = data;
    struct drm_device* dev = file->dev;

    struct drm_mode_object* obj = drm_mode_object_find(dev, val->plane_id, DRM_MODE_OBJECT_PLANE);
    if (!obj)
        return EINVAL;

    struct drm_plane* plane = containerof(obj, struct drm_plane, base);
    if (!plane_visible(file, plane))
        return EINVAL;

    mutex_lock(&dev->lock);
    val->crtc_id = plane->state.crtc_id;
    val->fb_id = plane->state.fb ? plane->state.fb->base.id : 0;

    val->possible_crtcs = crtc_mask_locked(
        dev,
        (const struct drm_crtc* const*)plane->possible_crtcs.data,
        vec_length(&plane->possible_crtcs)
    );
    mutex_unlock(&dev->lock);

    val->gamma_size = 0;
    if (val->format_type_ptr && val->count_format_types >= vec_length(&plane->formats)) {
        errno_t status =
            drm_copy_out(val->format_type_ptr, plane->formats.data, vec_length(&plane->formats) * sizeof(uint32_t));
        if (status)
            return status;
    }
    val->count_format_types = vec_length(&plane->formats);

    return 0;
}

errno_t drm_ioctl_mode_getplaneresources(struct drm_file* file, void* data) {
    struct drm_mode_get_plane_res* val = data;
    struct drm_device* dev = file->dev;
    errno_t status = 0;

    mutex_lock(&dev->lock);
    uint32_t count = 0;
    vec_foreach(&dev->planes, i) {
        if (plane_visible(file, vec_elem_get(&dev->planes, i)))
            count++;
    }

    if (val->plane_id_ptr && val->count_planes >= count) {
        size_t n = 0;
        vec_foreach(&dev->planes, i) {
            struct drm_plane* plane = vec_elem_get(&dev->planes, i);
            if (!plane_visible(file, plane))
                continue;

            status = drm_copy_out(val->plane_id_ptr + n * sizeof(uint32_t), &plane->base.id, sizeof(uint32_t));
            if (status)
                break;
            n++;
        }
    }
    mutex_unlock(&dev->lock);

    val->count_planes = count;
    return status;
}

static bool remove_framebuffer(struct drm_file* file, uint32_t fb_id) {
    struct drm_device* dev = file->dev;
    struct drm_framebuffer* owned = nullptr;
    struct drm_framebuffer* global = nullptr;

    mutex_lock(&file->lock);
    vec_foreach(&file->framebuffers, i) {
        if (vec_elem_get(&file->framebuffers, i)->base.id == fb_id) {
            owned = vec_elem_get(&file->framebuffers, i);
            vec_remove(&file->framebuffers, i);
            break;
        }
    }
    mutex_unlock(&file->lock);

    mutex_lock(&dev->lock);
    vec_foreach(&dev->framebuffers, i) {
        if (vec_elem_get(&dev->framebuffers, i)->base.id == fb_id) {
            global = vec_elem_get(&dev->framebuffers, i);
            vec_remove(&dev->framebuffers, i);
            break;
        }
    }
    mutex_unlock(&dev->lock);

    // Drop the references both lists held.
    if (owned)
        drm_framebuffer_unref(owned);
    if (global)
        drm_framebuffer_unref(global);
    clear_active_fb_if(file, fb_id);

    return owned != nullptr;
}

static errno_t add_framebuffer(
    struct drm_file* file,
    uint32_t handle,
    uint32_t width,
    uint32_t height,
    uint32_t format,
    uint32_t pitch,
    uint32_t* out_id
) {
    struct drm_device* dev = file->dev;
    const struct drm_driver* driver = dev->driver;

    struct drm_gem_object* bo = drm_file_get_bo(file, handle);
    if (!bo)
        return EINVAL;

    const struct drm_framebuffer_desc desc = {
        .bo = bo,
        .width = width,
        .height = height,
        .format = format,
        .pitch = pitch,
    };
    struct drm_framebuffer* fb;
    errno_t status;

    if (driver->create_fb)
        status = driver->create_fb(file, &desc, &fb);
    else
        status = drm_framebuffer_create(dev, &desc, &fb);

    // Drop our reference now that the framebuffer has its own.
    drm_gem_object_unref(bo);
    if (status)
        return status;

    mutex_lock(&file->lock);
    status = vec_push(&file->framebuffers, fb);
    mutex_unlock(&file->lock);

    if (status) {
        drm_framebuffer_unref(fb);
        return status;
    }

    // The device's list wants a reference of its own.
    drm_framebuffer_ref(fb);

    mutex_lock(&dev->lock);
    status = vec_push(&dev->framebuffers, fb);
    mutex_unlock(&dev->lock);

    if (status) {
        // Take it off the file's list again to free it.
        drm_framebuffer_unref(fb);
        remove_framebuffer(file, fb->base.id);
        return status;
    }

    *out_id = fb->base.id;
    return 0;
}

errno_t drm_ioctl_mode_addfb(struct drm_file* file, void* data) {
    struct drm_mode_fb_cmd* val = data;

    // The old call only gives us a bit depth to pick a format from.
    uint32_t fourcc;
    switch (val->bpp) {
    case 32:
        fourcc = DRM_FORMAT_XRGB8888;
        break;
    default:
        return EINVAL;
    }

    return add_framebuffer(file, val->handle, val->width, val->height, fourcc, val->pitch, &val->fb_id);
}

errno_t drm_ioctl_mode_addfb2(struct drm_file* file, void* data) {
    struct drm_mode_fb_cmd2* val = data;

    // We only do single-plane formats without modifiers for now.
    if (val->handles[0] == 0)
        return EINVAL;
    if (val->handles[1] != 0 || val->handles[2] != 0 || val->handles[3] != 0)
        return EINVAL;
    if (val->modifier[0] != 0)
        return EINVAL;

    return add_framebuffer(
        file,
        val->handles[0],
        val->width,
        val->height,
        val->pixel_format,
        val->pitches[0],
        &val->fb_id
    );
}

errno_t drm_ioctl_mode_rmfb(struct drm_file* file, void* data) {
    const uint32_t fb_id = *(uint32_t*)data;
    return remove_framebuffer(file, fb_id) ? 0 : ENOENT;
}

errno_t drm_ioctl_mode_closefb(struct drm_file* file, void* data) {
    struct drm_mode_closefb* val = data;
    remove_framebuffer(file, val->fb_id);
    return 0;
}

errno_t drm_ioctl_mode_dirtyfb(struct drm_file* file, void* data) {
    struct drm_mode_fb_dirty_cmd* val = data;

    struct drm_framebuffer* fb = drm_file_framebuffer(file, val->fb_id);
    if (!fb)
        return ENOENT;

    mutex_lock(&file->lock);
    const bool target = file->active_fb && file->active_fb->base.id == fb->base.id;
    mutex_unlock(&file->lock);

    drm_framebuffer_unref(fb);

    // Only redraw if this framebuffer is on the screen.
    if (target)
        drm_commit(file->dev);
    return 0;
}

static bool crtc_exists(struct drm_device* dev, uint32_t crtc_id) {
    return drm_mode_object_find(dev, crtc_id, DRM_MODE_OBJECT_CRTC) != nullptr;
}

errno_t drm_ioctl_mode_getcrtc(struct drm_file* file, void* data) {
    struct drm_mode_crtc* val = data;
    struct drm_device* dev = file->dev;

    if (!crtc_exists(dev, val->crtc_id))
        return EINVAL;

    mutex_lock(&file->lock);
    const bool active = file->active_fb && file->active_crtc_id == val->crtc_id;
    val->fb_id = active ? file->active_fb->base.id : 0;
    mutex_unlock(&file->lock);

    val->mode_valid = 0;
    if (active) {
        mutex_lock(&dev->lock);
        // TODO: Track the mode per CRTC instead of reporting the first connector's preferred one.
        if (!vec_is_empty(&dev->connectors)) {
            struct drm_connector* conn = vec_elem_get(&dev->connectors, 0);
            if (!vec_is_empty(&conn->modes)) {
                val->mode = vec_elem_get(&conn->modes, 0);
                val->mode_valid = 1;
            }
        }
        mutex_unlock(&dev->lock);
    }

    return 0;
}

errno_t drm_ioctl_mode_setcrtc(struct drm_file* file, void* data) {
    struct drm_mode_crtc* val = data;

    // TODO: Turn the CRTC off when there's no framebuffer.
    if (val->fb_id == 0) {
        return 0;
    }

    if (!crtc_exists(file->dev, val->crtc_id))
        return EINVAL;

    struct drm_framebuffer* fb = drm_file_framebuffer(file, val->fb_id);
    if (!fb)
        return EINVAL;

    // Remember what this file put on the screen for GETCRTC and DIRTYFB.
    set_active_fb(file, val->crtc_id, fb);

    set_primary_fb(file, val->crtc_id, fb);
    drm_framebuffer_unref(fb);
    drm_commit_modeset(file);

    return 0;
}

errno_t drm_ioctl_mode_page_flip(struct drm_file* file, void* data) {
    struct drm_mode_crtc_page_flip* val = data;

    struct drm_framebuffer* fb = drm_file_framebuffer(file, val->fb_id);
    if (!fb)
        return ENOENT;

    // Reserve the event before flipping because the flip can't be undone.
    struct drm_pending_event* event = nullptr;
    if (val->flags & DRM_MODE_PAGE_FLIP_EVENT) {
        errno_t status = drm_event_reserve(file, &event);
        if (status) {
            drm_framebuffer_unref(fb);
            return status;
        }
    }

    set_active_fb(file, val->crtc_id, fb);

    set_primary_fb(file, val->crtc_id, fb);
    drm_framebuffer_unref(fb);
    drm_commit_modeset(file);

    // Send the event right away since there's no vblank to wait for.
    if (event)
        drm_event_queue_flip(file, event, val->user_data);
    return 0;
}

static errno_t cursor_set_image(struct drm_device* dev, const struct drm_mode_cursor2* req, struct drm_gem_object* bo) {
    struct drm_framebuffer* fb = nullptr;
    if (bo) {
        uint32_t pitch;
        if (__builtin_mul_overflow(req->width, 4, &pitch))
            return EINVAL;

        // Cursor images always come in as ARGB.
        // TODO: What if they don't?? Just pray this doesn't happen.
        const struct drm_framebuffer_desc desc = {
            .bo = bo,
            .width = req->width,
            .height = req->height,
            .format = DRM_FORMAT_ARGB8888,
            .pitch = pitch,
        };
        errno_t status = drm_framebuffer_create(dev, &desc, &fb);
        if (status)
            return status;
    }

    mutex_lock(&dev->lock);
    struct drm_plane* plane = drm_plane_find_locked(dev, DRM_PLANE_TYPE_CURSOR);
    if (!plane) {
        mutex_unlock(&dev->lock);
        if (fb)
            drm_framebuffer_unref(fb);
        return ENOTTY;
    }

    struct drm_plane_state* state = &plane->state;
    struct drm_framebuffer* old = state->fb;
    state->crtc_id = req->crtc_id;
    state->crtc_w = req->width;
    state->crtc_h = req->height;
    state->src_x = 0;
    state->src_y = 0;
    // Source sizes come in 16.16 fixed point.
    state->src_w = req->width << 16;
    state->src_h = req->height << 16;
    state->hot_x = req->hot_x;
    state->hot_y = req->hot_y;
    state->fb = fb;
    mutex_unlock(&dev->lock);

    if (old)
        drm_framebuffer_unref(old);

    drm_commit(dev);
    return 0;
}

static errno_t cursor_move(struct drm_device* dev, const struct drm_mode_cursor2* req) {
    mutex_lock(&dev->lock);
    struct drm_plane* plane = drm_plane_find_locked(dev, DRM_PLANE_TYPE_CURSOR);
    if (plane) {
        plane->state.crtc_id = req->crtc_id;
        plane->state.crtc_x = req->x;
        plane->state.crtc_y = req->y;
    }
    mutex_unlock(&dev->lock);

    if (!plane)
        return ENOTTY;

    drm_commit(dev);
    return 0;
}

void drm_cursor_clear(struct drm_device* dev) {
    const struct drm_mode_cursor2 req = {};
    cursor_set_image(dev, &req, nullptr);
}

static errno_t set_cursor(struct drm_file* file, const struct drm_mode_cursor2* req) {
    struct drm_device* dev = file->dev;

    if (req->flags & DRM_MODE_CURSOR_BO) {
        // Remember to hide the cursor when this file closes.
        file->cursor_used = true;

        errno_t status;
        if (req->handle == 0) {
            // A handle of zero hides the cursor.
            const struct drm_mode_cursor2 hide = {.crtc_id = req->crtc_id};
            status = cursor_set_image(dev, &hide, nullptr);
        } else {
            struct drm_gem_object* bo = drm_file_get_bo(file, req->handle);
            if (!bo)
                return EINVAL;
            status = cursor_set_image(dev, req, bo);
            drm_gem_object_unref(bo);
        }
        if (status)
            return status;
    }

    if (req->flags & DRM_MODE_CURSOR_MOVE)
        return cursor_move(dev, req);

    return 0;
}

errno_t drm_ioctl_mode_cursor(struct drm_file* file, void* data) {
    struct drm_mode_cursor* val = data;

    // The old cursor ioctl is the same call without a hotspot.
    const struct drm_mode_cursor2 req = {
        .flags = val->flags,
        .crtc_id = val->crtc_id,
        .x = val->x,
        .y = val->y,
        .width = val->width,
        .height = val->height,
        .handle = val->handle,
    };

    return set_cursor(file, &req);
}

errno_t drm_ioctl_mode_cursor2(struct drm_file* file, void* data) {
    return set_cursor(file, data);
}

errno_t drm_ioctl_mode_setgamma(struct drm_file* file, void* data) {
    log_warn("DRM_IOCTL_MODE_SETGAMMA is a stub!\n");
    return 0;
}
