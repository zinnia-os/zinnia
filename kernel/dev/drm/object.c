// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "drm: " fmt

#include <core/assert.h>
#include <core/utils.h>
#include <dev/drm/private.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <stdcountof.h>
#include <stdint.h>
#include <string.h>

errno_t drm_mode_object_add(
    struct drm_device* dev,
    struct drm_mode_object* obj,
    enum drm_mode_object_type type,
    void (*free_cb)(struct drm_mode_object* obj)
) {
    obj->dev = dev;
    obj->id = atomic_fetch_add(&dev->next_id, 1, ATOMIC_ACQ_REL);
    obj->type = type;
    obj->free_cb = free_cb;
    refcount_init(&obj->rc);

    mutex_lock(&dev->lock);
    errno_t status = radix_insert(&dev->objects, obj->id, obj);
    mutex_unlock(&dev->lock);

    return status;
}

static void object_remove(struct drm_device* dev, struct drm_mode_object* obj) {
    mutex_lock(&dev->lock);
    radix_remove(&dev->objects, obj->id);
    mutex_unlock(&dev->lock);
}

void drm_mode_object_ref(struct drm_mode_object* obj) {
    // Objects without a free callback live as long as the device and aren't counted.
    if (obj->free_cb)
        refcount_inc(&obj->rc);
}

void drm_mode_object_unref(struct drm_mode_object* obj) {
    if (!obj->free_cb || !refcount_dec(&obj->rc))
        return;
    object_remove(obj->dev, obj);
    obj->free_cb(obj);
}

struct drm_mode_object* drm_mode_object_find(struct drm_device* dev, uint32_t id, enum drm_mode_object_type type) {
    mutex_lock(&dev->lock);

    struct drm_mode_object* obj = radix_lookup(&dev->objects, id);
    if (obj && type != DRM_MODE_OBJECT_ANY && obj->type != type)
        obj = nullptr;

    // Skip objects that are already being freed.
    if (obj && obj->free_cb && !refcount_inc_not_zero(&obj->rc))
        obj = nullptr;

    mutex_unlock(&dev->lock);

    return obj;
}

static const struct drm_prop_enum_entry plane_type_entries[] = {
    {DRM_PLANE_TYPE_OVERLAY, "Overlay"},
    {DRM_PLANE_TYPE_PRIMARY, "Primary"},
    {DRM_PLANE_TYPE_CURSOR, "Cursor"},
};

static errno_t create_property(struct drm_device* dev, const struct drm_property* template, struct drm_property** out) {
    struct drm_property* prop = mem_alloc(sizeof(*prop), 0);
    if (!prop)
        return ENOMEM;

    *prop = *template;

    errno_t status = drm_mode_object_add(dev, &prop->base, DRM_MODE_OBJECT_PROPERTY, nullptr);
    if (status) {
        mem_free(prop, sizeof(*prop));
        return status;
    }
    *out = prop;
    return 0;
}

errno_t drm_create_standard_properties(struct drm_device* dev) {
    const struct {
        struct drm_property** slot;
        struct drm_property template;
    } props[] = {
        {
            &dev->props.type,
            {
                .name = "type",
                .flags = DRM_MODE_PROP_ENUM | DRM_MODE_PROP_IMMUTABLE,
                .kind = DRM_PROP_KIND_ENUM,
                .enums = {plane_type_entries, countof(plane_type_entries)},
            },
        },
        {
            &dev->props.fb_id,
            {
                .name = "FB_ID",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_OBJECT,
                .kind = DRM_PROP_KIND_OBJECT,
                .object = DRM_MODE_OBJECT_FB,
            },
        },
        {
            &dev->props.crtc_id,
            {
                .name = "CRTC_ID",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_OBJECT,
                .kind = DRM_PROP_KIND_OBJECT,
                .object = DRM_MODE_OBJECT_CRTC,
            },
        },
        {
            &dev->props.src_x,
            {
                .name = "SRC_X",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_RANGE,
                .kind = DRM_PROP_KIND_RANGE,
                .range = {0, UINT32_MAX},
            },
        },
        {
            &dev->props.src_y,
            {
                .name = "SRC_Y",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_RANGE,
                .kind = DRM_PROP_KIND_RANGE,
                .range = {0, UINT32_MAX},
            },
        },
        {
            &dev->props.src_w,
            {
                .name = "SRC_W",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_RANGE,
                .kind = DRM_PROP_KIND_RANGE,
                .range = {0, UINT32_MAX},
            },
        },
        {
            &dev->props.src_h,
            {
                .name = "SRC_H",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_RANGE,
                .kind = DRM_PROP_KIND_RANGE,
                .range = {0, UINT32_MAX},
            },
        },
        {
            &dev->props.crtc_x,
            {
                .name = "CRTC_X",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_SIGNED_RANGE,
                .kind = DRM_PROP_KIND_SIGNED_RANGE,
                .signed_range = {INT32_MIN, INT32_MAX},
            },
        },
        {
            &dev->props.crtc_y,
            {
                .name = "CRTC_Y",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_SIGNED_RANGE,
                .kind = DRM_PROP_KIND_SIGNED_RANGE,
                .signed_range = {INT32_MIN, INT32_MAX},
            },
        },
        {
            &dev->props.crtc_w,
            {
                .name = "CRTC_W",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_RANGE,
                .kind = DRM_PROP_KIND_RANGE,
                .range = {0, UINT32_MAX},
            },
        },
        {
            &dev->props.crtc_h,
            {
                .name = "CRTC_H",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_RANGE,
                .kind = DRM_PROP_KIND_RANGE,
                .range = {0, UINT32_MAX},
            },
        },
        {
            &dev->props.mode_id,
            {
                .name = "MODE_ID",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_BLOB,
                .kind = DRM_PROP_KIND_BLOB,
            },
        },
        {
            &dev->props.active,
            {
                .name = "ACTIVE",
                .flags = DRM_MODE_PROP_ATOMIC | DRM_MODE_PROP_RANGE,
                .kind = DRM_PROP_KIND_RANGE,
                .range = {0, 1},
            },
        },
    };

    for (size_t i = 0; i < countof(props); i++) {
        errno_t status = create_property(dev, &props[i].template, props[i].slot);
        if (status)
            return status;
    }

    return 0;
}

errno_t drm_crtc_create(struct drm_device* dev, struct drm_crtc** out) {
    struct drm_crtc* crtc = mem_alloc(sizeof(*crtc), 0);
    if (!crtc)
        return ENOMEM;

    errno_t status = drm_mode_object_add(dev, &crtc->base, DRM_MODE_OBJECT_CRTC, nullptr);
    if (status)
        goto fail;

    mutex_lock(&dev->lock);
    status = vec_push(&dev->crtcs, crtc);
    mutex_unlock(&dev->lock);

    if (status)
        goto fail_object;

    *out = crtc;
    return 0;

fail_object:
    object_remove(dev, &crtc->base);
fail:
    mem_free(crtc, sizeof(*crtc));
    return status;
}

static void encoder_free(struct drm_encoder* encoder) {
    vec_destroy(&encoder->possible_crtcs);
    mem_free(encoder, sizeof(*encoder));
}

errno_t drm_encoder_create(struct drm_device* dev, const struct drm_encoder_desc* desc, struct drm_encoder** out) {
    struct drm_encoder* encoder = mem_alloc(sizeof(*encoder), 0);
    if (!encoder)
        return ENOMEM;

    vec_init(&encoder->possible_crtcs);
    encoder->active_crtc = desc->crtc;

    errno_t status;
    for (size_t i = 0; i < desc->num_possible_crtcs; i++) {
        status = vec_push(&encoder->possible_crtcs, desc->possible_crtcs[i]);
        if (status)
            goto fail;
    }

    status = drm_mode_object_add(dev, &encoder->base, DRM_MODE_OBJECT_ENCODER, nullptr);
    if (status)
        goto fail;

    mutex_lock(&dev->lock);
    status = vec_push(&dev->encoders, encoder);
    mutex_unlock(&dev->lock);

    if (status)
        goto fail_object;

    *out = encoder;
    return 0;

fail_object:
    object_remove(dev, &encoder->base);
fail:
    encoder_free(encoder);
    return status;
}

static void connector_free(struct drm_mode_object* obj) {
    struct drm_connector* connector = containerof(obj, struct drm_connector, base);
    vec_destroy(&connector->modes);
    vec_destroy(&connector->possible_encoders);
    mem_free(connector, sizeof(*connector));
}

errno_t drm_connector_create(
    struct drm_device* dev,
    const struct drm_connector_desc* desc,
    struct drm_connector** out
) {
    struct drm_connector* connector = mem_alloc(sizeof(*connector), 0);
    if (!connector)
        return ENOMEM;

    connector->state = desc->status;
    connector->connector_type = desc->type;
    connector->connector_type_id = atomic_fetch_add(&dev->connector_type_ids[desc->type], 1, ATOMIC_RELAXED) + 1;
    connector->crtc_id = 0;
    vec_init(&connector->modes);
    vec_init(&connector->possible_encoders);

    errno_t status;
    for (size_t i = 0; i < desc->num_modes; i++) {
        status = vec_push(&connector->modes, desc->modes[i]);
        if (status)
            goto fail;
    }
    for (size_t i = 0; i < desc->num_possible_encoders; i++) {
        status = vec_push(&connector->possible_encoders, desc->possible_encoders[i]);
        if (status)
            goto fail;
    }

    status = drm_mode_object_add(dev, &connector->base, DRM_MODE_OBJECT_CONNECTOR, connector_free);
    if (status)
        goto fail;

    mutex_lock(&dev->lock);
    status = vec_push(&dev->connectors, connector);
    mutex_unlock(&dev->lock);

    if (status) {
        // Drop the only reference to free the connector.
        drm_mode_object_unref(&connector->base);
        return status;
    }

    *out = connector;
    return 0;

fail:
    connector_free(&connector->base);
    return status;
}

struct drm_plane* drm_plane_find_locked(struct drm_device* dev, enum drm_plane_type type) {
    vec_foreach(&dev->planes, i) {
        if (vec_elem_get(&dev->planes, i)->plane_type == type)
            return vec_elem_get(&dev->planes, i);
    }
    return nullptr;
}

static void plane_free(struct drm_plane* plane) {
    vec_destroy(&plane->possible_crtcs);
    vec_destroy(&plane->formats);
    mem_free(plane, sizeof(*plane));
}

errno_t drm_plane_create(struct drm_device* dev, const struct drm_plane_desc* desc, struct drm_plane** out) {
    struct drm_plane* plane = mem_alloc(sizeof(*plane), 0);
    if (!plane)
        return ENOMEM;

    plane->plane_type = desc->type;
    vec_init(&plane->possible_crtcs);
    vec_init(&plane->formats);

    errno_t status;
    for (size_t i = 0; i < desc->num_possible_crtcs; i++) {
        status = vec_push(&plane->possible_crtcs, desc->possible_crtcs[i]);
        if (status)
            goto fail;
    }
    for (size_t i = 0; i < desc->num_formats; i++) {
        status = vec_push(&plane->formats, desc->formats[i]);
        if (status)
            goto fail;
    }

    status = drm_mode_object_add(dev, &plane->base, DRM_MODE_OBJECT_PLANE, nullptr);
    if (status)
        goto fail;

    mutex_lock(&dev->lock);
    status = vec_push(&dev->planes, plane);
    mutex_unlock(&dev->lock);

    if (status)
        goto fail_object;

    *out = plane;
    return 0;

fail_object:
    object_remove(dev, &plane->base);
fail:
    plane_free(plane);
    return status;
}

void drm_plane_state_get(struct drm_plane* plane, struct drm_plane_state* out) {
    struct drm_device* dev = plane->base.dev;

    mutex_lock(&dev->lock);
    *out = plane->state;
    if (out->fb)
        drm_framebuffer_ref(out->fb);
    mutex_unlock(&dev->lock);
}

void drm_plane_state_put(struct drm_plane_state* state) {
    if (state->fb)
        drm_framebuffer_unref(state->fb);
}

static void framebuffer_free(struct drm_mode_object* obj) {
    struct drm_framebuffer* fb = containerof(obj, struct drm_framebuffer, base);
    drm_gem_object_unref(fb->bo);
    mem_free(fb, sizeof(*fb));
}

errno_t drm_framebuffer_create(
    struct drm_device* dev,
    const struct drm_framebuffer_desc* desc,
    struct drm_framebuffer** out
) {
    struct drm_framebuffer* fb = mem_alloc(sizeof(*fb), 0);
    if (!fb)
        return ENOMEM;

    fb->format = desc->format;
    fb->width = desc->width;
    fb->height = desc->height;
    fb->pitch = desc->pitch;
    fb->offset = 0;
    fb->bo = desc->bo;

    errno_t status = drm_mode_object_add(dev, &fb->base, DRM_MODE_OBJECT_FB, framebuffer_free);
    if (status) {
        mem_free(fb, sizeof(*fb));
        return status;
    }
    drm_gem_object_ref(desc->bo);
    *out = fb;
    return 0;
}

void drm_framebuffer_ref(struct drm_framebuffer* fb) {
    drm_mode_object_ref(&fb->base);
}

void drm_framebuffer_unref(struct drm_framebuffer* fb) {
    drm_mode_object_unref(&fb->base);
}

void drm_mode_objects_destroy(struct drm_device* dev) {
    void* found;
    uint64_t index;
    while (radix_gang_lookup(&dev->objects, 0, 1, &found, &index)) {
        struct drm_mode_object* obj = found;
        radix_remove(&dev->objects, index);

        // Nobody else can hold a reference before the device is registered.
        switch (obj->type) {
        case DRM_MODE_OBJECT_CRTC:
            mem_free(containerof(obj, struct drm_crtc, base), sizeof(struct drm_crtc));
            break;
        case DRM_MODE_OBJECT_ENCODER:
            encoder_free(containerof(obj, struct drm_encoder, base));
            break;
        case DRM_MODE_OBJECT_CONNECTOR:
            connector_free(obj);
            break;
        case DRM_MODE_OBJECT_PLANE:
            plane_free(containerof(obj, struct drm_plane, base));
            break;
        case DRM_MODE_OBJECT_PROPERTY:
            mem_free(containerof(obj, struct drm_property, base), sizeof(struct drm_property));
            break;
        default:
            break;
        }
    }
}

static size_t copy_prop_values(struct drm_prop_value* out, const struct drm_prop_value* values, size_t count) {
    assert(count <= DRM_MAX_OBJECT_PROPS, "Too many properties (%zu)", count);
    memcpy(out, values, count * sizeof(*values));
    return count;
}

size_t drm_crtc_prop_values(struct drm_device* dev, struct drm_crtc* crtc, struct drm_prop_value* out) {
    const struct drm_prop_value values[] = {
        {dev->props.active->base.id, crtc->active},
        {dev->props.mode_id->base.id, crtc->mode_id},
    };
    return copy_prop_values(out, values, countof(values));
}

size_t drm_connector_prop_values(struct drm_device* dev, struct drm_connector* connector, struct drm_prop_value* out) {
    const struct drm_prop_value values[] = {{dev->props.crtc_id->base.id, connector->crtc_id}};
    return copy_prop_values(out, values, countof(values));
}

size_t drm_plane_prop_values(struct drm_device* dev, struct drm_plane* plane, struct drm_prop_value* out) {
    const struct drm_plane_state* s = &plane->state;
    const struct drm_prop_value values[] = {
        {dev->props.type->base.id, plane->plane_type},
        {dev->props.fb_id->base.id, s->fb ? s->fb->base.id : 0},
        {dev->props.crtc_id->base.id, s->crtc_id},
        {dev->props.src_x->base.id, s->src_x},
        {dev->props.src_y->base.id, s->src_y},
        {dev->props.src_w->base.id, s->src_w},
        {dev->props.src_h->base.id, s->src_h},
        {dev->props.crtc_x->base.id, (uint64_t)(int64_t)s->crtc_x},
        {dev->props.crtc_y->base.id, (uint64_t)(int64_t)s->crtc_y},
        {dev->props.crtc_w->base.id, s->crtc_w},
        {dev->props.crtc_h->base.id, s->crtc_h},
    };

    return copy_prop_values(out, values, countof(values));
}

errno_t drm_gem_object_init(
    struct drm_device* dev,
    struct drm_gem_object* obj,
    const struct drm_gem_funcs* funcs,
    size_t size,
    struct vmo* vmo
) {
    const size_t pages = DIV_CEIL(size, page_size());

    refcount_init(&obj->rc);
    obj->dev = dev;
    obj->size = size;
    obj->vmo = vmo;
    obj->name = 0;
    obj->handle_count = 0;
    obj->funcs = funcs;

    // Give each buffer its own set of fake mmap offsets.
    mutex_lock(&dev->lock);
    const uint64_t page = dev->next_offset_page;
    errno_t status = radix_insert(&dev->offsets, page, obj);
    if (!status)
        dev->next_offset_page += pages;
    mutex_unlock(&dev->lock);

    if (status)
        return status;

    obj->offset = page * page_size();
    return 0;
}

void drm_gem_object_ref(struct drm_gem_object* obj) {
    refcount_inc(&obj->rc);
}

void drm_gem_object_unref(struct drm_gem_object* obj) {
    if (!refcount_dec(&obj->rc))
        return;

    struct drm_device* dev = obj->dev;

    mutex_lock(&dev->lock);
    radix_remove(&dev->offsets, obj->offset / page_size());
    mutex_unlock(&dev->lock);

    vmo_unref(obj->vmo);
    obj->funcs->free(obj);
}

struct drm_gem_object* drm_gem_object_by_offset(struct drm_device* dev, uint64_t offset) {
    if (offset % page_size())
        return nullptr;

    mutex_lock(&dev->lock);
    struct drm_gem_object* obj = radix_lookup(&dev->offsets, offset / page_size());
    if (obj && !refcount_inc_not_zero(&obj->rc))
        obj = nullptr;
    mutex_unlock(&dev->lock);

    return obj;
}

static void shmem_free(struct drm_gem_object* obj) {
    mem_free(obj, sizeof(*obj));
}

static const struct drm_gem_funcs shmem_funcs = {
    .free = shmem_free,
};

errno_t drm_gem_shmem_create(struct drm_device* dev, size_t size, struct drm_gem_object** out) {
    struct drm_gem_object* obj = mem_alloc(sizeof(*obj), 0);
    if (!obj)
        return ENOMEM;

    struct vmo* vmo;
    errno_t status = vmo_new_anon(&vmo);
    if (status) {
        mem_free(obj, sizeof(*obj));
        return status;
    }

    status = drm_gem_object_init(dev, obj, &shmem_funcs, size, vmo);
    if (status) {
        vmo_unref(vmo);
        mem_free(obj, sizeof(*obj));
        return status;
    }
    *out = obj;
    return 0;
}
