// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "drm: " fmt

#include <core/print.h>
#include <core/utils.h>
#include <dev/drm/private.h>
#include <string.h>

static struct drm_property* property_by_id(struct drm_device* dev, uint32_t id) {
    struct drm_mode_object* obj = drm_mode_object_find(dev, id, DRM_MODE_OBJECT_PROPERTY);
    return obj ? containerof(obj, struct drm_property, base) : nullptr;
}

static bool property_visible(struct drm_file* file, uint32_t prop_id) {
    struct drm_property* prop = property_by_id(file->dev, prop_id);
    if (!prop)
        return false;
    // Clients that didn't ask for atomic don't get to see atomic properties.
    return atomic_load(&file->atomic_cap, ATOMIC_RELAXED) || !(prop->flags & DRM_MODE_PROP_ATOMIC);
}

size_t drm_visible_prop_values(struct drm_file* file, struct drm_prop_value* props, size_t count) {
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        if (property_visible(file, props[i].id))
            props[n++] = props[i];
    }
    return n;
}

errno_t drm_write_prop_values(
    uint64_t props_ptr,
    uint64_t values_ptr,
    uint32_t* count_props,
    const struct drm_prop_value* props,
    size_t count
) {
    // Only fill the arrays if userspace made them big enough.
    if (props_ptr && values_ptr && *count_props >= count) {
        for (size_t i = 0; i < count; i++) {
            errno_t status = drm_copy_out(props_ptr + i * sizeof(uint32_t), &props[i].id, sizeof(uint32_t));
            if (status)
                return status;
            status = drm_copy_out(values_ptr + i * sizeof(uint64_t), &props[i].value, sizeof(uint64_t));
            if (status)
                return status;
        }
    }
    *count_props = count;

    return 0;
}

errno_t drm_ioctl_mode_getproperty(struct drm_file* file, void* data) {
    struct drm_mode_get_property* val = data;

    struct drm_property* info = property_by_id(file->dev, val->prop_id);
    if (!info)
        return EINVAL;
    if ((info->flags & DRM_MODE_PROP_ATOMIC) && !atomic_load(&file->atomic_cap, ATOMIC_RELAXED))
        return EINVAL;

    const size_t value_capacity = val->count_values;
    const size_t enum_capacity = val->count_enum_blobs;

    memset(val->name, 0, sizeof(val->name));
    const size_t n = MIN(strlen(info->name), sizeof(val->name) - 1);
    memcpy(val->name, info->name, n);
    val->flags = info->flags;
    val->count_values = 0;
    val->count_enum_blobs = 0;

    switch (info->kind) {
    case DRM_PROP_KIND_RANGE:
        val->count_values = 2;
        if (val->values_ptr && value_capacity >= 2) {
            const uint64_t values[2] = {info->range.min, info->range.max};
            return drm_copy_out(val->values_ptr, values, sizeof(values));
        }
        break;
    case DRM_PROP_KIND_SIGNED_RANGE:
        val->count_values = 2;
        if (val->values_ptr && value_capacity >= 2) {
            const uint64_t values[2] = {(uint64_t)info->signed_range.min, (uint64_t)info->signed_range.max};
            return drm_copy_out(val->values_ptr, values, sizeof(values));
        }
        break;
    case DRM_PROP_KIND_OBJECT:
        val->count_values = 1;
        if (val->values_ptr && value_capacity >= 1) {
            const uint64_t value = info->object;
            return drm_copy_out(val->values_ptr, &value, sizeof(value));
        }
        break;
    case DRM_PROP_KIND_BLOB:
        break;
    case DRM_PROP_KIND_ENUM:
        val->count_enum_blobs = info->enums.count;
        if (val->enum_blob_ptr && enum_capacity >= info->enums.count) {
            for (size_t i = 0; i < info->enums.count; i++) {
                struct drm_mode_property_enum e = {.value = info->enums.entries[i].value};
                const size_t m = MIN(strlen(info->enums.entries[i].name), sizeof(e.name) - 1);
                memcpy(e.name, info->enums.entries[i].name, m);
                errno_t status = drm_copy_out(val->enum_blob_ptr + i * sizeof(e), &e, sizeof(e));
                if (status)
                    return status;
            }
        }
        break;
    }

    return 0;
}

errno_t drm_ioctl_mode_obj_getproperties(struct drm_file* file, void* data) {
    struct drm_mode_obj_get_properties* val = data;
    struct drm_device* dev = file->dev;

    struct drm_prop_value props[DRM_MAX_OBJECT_PROPS];
    size_t count = 0;
    struct drm_mode_object* obj;
    switch (val->obj_type) {
    case DRM_MODE_OBJECT_CRTC:
    case DRM_MODE_OBJECT_CONNECTOR:
    case DRM_MODE_OBJECT_PLANE:
    case DRM_MODE_OBJECT_ENCODER:
        obj = drm_mode_object_find(dev, val->obj_id, val->obj_type);
        if (!obj)
            return EINVAL;
        break;
    default:
        log_warn("Unknown object type: %u\n", val->obj_type);
        return EINVAL;
    }

    mutex_lock(&dev->lock);
    switch (val->obj_type) {
    case DRM_MODE_OBJECT_CRTC:
        count = drm_crtc_prop_values(dev, containerof(obj, struct drm_crtc, base), props);
        break;
    case DRM_MODE_OBJECT_CONNECTOR:
        count = drm_connector_prop_values(dev, containerof(obj, struct drm_connector, base), props);
        break;
    case DRM_MODE_OBJECT_PLANE:
        count = drm_plane_prop_values(dev, containerof(obj, struct drm_plane, base), props);
        break;
    default:
        break;
    }
    mutex_unlock(&dev->lock);

    drm_mode_object_unref(obj);

    count = drm_visible_prop_values(file, props, count);

    return drm_write_prop_values(val->props_ptr, val->prop_values_ptr, &val->count_props, props, count);
}

errno_t drm_ioctl_mode_setproperty(struct drm_file* file, void* data) {
    log_warn("DRM_IOCTL_MODE_SETPROPERTY is a stub!\n");
    return 0;
}
