// SPDX-License-Identifier: BSD-3-Clause

#include <dev/drm/private.h>

constexpr uint32_t DRM_MAX_DUMB_SIZE = 16384;

struct drm_gem_object* drm_file_get_bo(struct drm_file* file, uint32_t handle) {
    mutex_lock(&file->lock);
    struct drm_gem_object* bo = radix_lookup(&file->handles, handle);
    if (bo)
        drm_gem_object_ref(bo);
    mutex_unlock(&file->lock);
    return bo;
}

bool drm_file_find_handle_locked(struct drm_file* file, struct drm_gem_object* bo, uint32_t* out_handle) {
    uint64_t index = 0;
    void* found;
    while (radix_gang_lookup(&file->handles, index, 1, &found, &index)) {
        if (found == bo) {
            *out_handle = index;
            return true;
        }
        index++;
    }

    return false;
}

static errno_t file_insert_bo(struct drm_file* file, struct drm_gem_object* bo, uint32_t* out_handle) {
    if (file->dev->driver->import_bo) {
        errno_t status = file->dev->driver->import_bo(file, bo);
        if (status)
            return status;
    }

    mutex_lock(&file->lock);
    const uint32_t handle = file->next_handle;
    errno_t status = radix_insert(&file->handles, handle, bo);
    if (!status)
        file->next_handle++;
    mutex_unlock(&file->lock);

    if (status)
        return status;

    // The handle keeps the buffer alive from here on.
    drm_gem_object_ref(bo);

    // Count handles across all files to know when the global name can go.
    mutex_lock(&file->dev->lock);
    bo->handle_count++;
    mutex_unlock(&file->dev->lock);

    *out_handle = handle;
    return 0;
}

void drm_gem_handle_drop(struct drm_gem_object* bo) {
    struct drm_device* dev = bo->dev;

    mutex_lock(&dev->lock);
    if (--bo->handle_count == 0 && bo->name) {
        radix_remove(&dev->names, bo->name);
        bo->name = 0;
    }
    mutex_unlock(&dev->lock);

    drm_gem_object_unref(bo);
}

static bool file_remove_handle(struct drm_file* file, uint32_t handle) {
    mutex_lock(&file->lock);
    struct drm_gem_object* bo = radix_remove(&file->handles, handle);
    mutex_unlock(&file->lock);

    if (!bo)
        return false;

    drm_gem_handle_drop(bo);
    return true;
}

errno_t drm_ioctl_gem_close(struct drm_file* file, void* data) {
    struct drm_gem_close* val = data;
    // Closing a handle that isn't there is not an error.
    file_remove_handle(file, val->handle);
    return 0;
}

static errno_t shmem_create_dumb(
    struct drm_file* file,
    uint32_t width,
    uint32_t height,
    uint32_t bpp,
    struct drm_gem_object** out_bo,
    uint32_t* out_pitch
) {
    if (bpp != 32 || width == 0 || height == 0)
        return EINVAL;
    if (width > DRM_MAX_DUMB_SIZE || height > DRM_MAX_DUMB_SIZE)
        return EINVAL;

    const uint32_t bytes_per_pixel = (bpp + 7) / 8;
    const uint32_t pitch = width * bytes_per_pixel;
    const size_t size = (size_t)pitch * height;

    errno_t status = drm_gem_shmem_create(file->dev, size, out_bo);
    if (status)
        return status;

    *out_pitch = pitch;
    return 0;
}

errno_t drm_ioctl_mode_create_dumb(struct drm_file* file, void* data) {
    struct drm_mode_create_dumb* val = data;
    const struct drm_driver* driver = file->dev->driver;

    // Drivers without the hook get plain shmem buffers.
    typeof(driver->create_dumb) create_dumb = driver->create_dumb ? driver->create_dumb : shmem_create_dumb;

    struct drm_gem_object* bo;
    uint32_t pitch;
    errno_t status = create_dumb(file, val->width, val->height, val->bpp, &bo, &pitch);
    if (status)
        return status;

    uint32_t handle;
    status = file_insert_bo(file, bo, &handle);
    if (!status) {
        val->handle = handle;
        val->pitch = pitch;
        val->size = bo->size;
    }
    // Drop our reference now that the handle has its own.
    drm_gem_object_unref(bo);

    return status;
}

errno_t drm_ioctl_mode_map_dumb(struct drm_file* file, void* data) {
    struct drm_mode_map_dumb* val = data;

    struct drm_gem_object* bo = drm_file_get_bo(file, val->handle);
    if (!bo)
        return EINVAL;

    // Userspace hands this offset to mmap on the card to get at the buffer.
    val->offset = bo->offset;
    drm_gem_object_unref(bo);

    return 0;
}

errno_t drm_ioctl_mode_destroy_dumb(struct drm_file* file, void* data) {
    struct drm_mode_destroy_dumb* val = data;
    return file_remove_handle(file, val->handle) ? 0 : EINVAL;
}
