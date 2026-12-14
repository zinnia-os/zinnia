// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "drm: " fmt

#include <core/assert.h>
#include <core/clock.h>
#include <core/print.h>
#include <core/time.h>
#include <core/utils.h>
#include <dev/drm/private.h>
#include <dev/tty/vt.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <mem/vma.h>

constexpr size_t DRM_EVENT_SPACE = 4096;

static _Atomic(uint32_t) card_counter;

errno_t drm_event_reserve(struct drm_file* file, struct drm_pending_event** out) {
    struct drm_pending_event* e = mem_alloc(sizeof(*e), 0);
    if (!e)
        return ENOMEM;

    // Each file only gets a fixed budget for unread events.
    mutex_lock(&file->lock);
    const bool fits = file->event_space >= sizeof(e->event);
    if (fits)
        file->event_space -= sizeof(e->event);
    mutex_unlock(&file->lock);

    if (!fits) {
        mem_free(e, sizeof(*e));
        return ENOMEM;
    }
    *out = e;
    return 0;
}

void drm_event_cancel(struct drm_file* file, struct drm_pending_event* event) {
    mutex_lock(&file->lock);
    file->event_space += sizeof(event->event);
    mutex_unlock(&file->lock);
    mem_free(event, sizeof(*event));
}

void drm_event_queue_flip(struct drm_file* file, struct drm_pending_event* e, uint64_t user_data) {
    const timeval_t now = time_tv_from_nano(clock_get_elapsed_ns());
    e->event = (struct drm_page_flip_event){
        .event_type = DRM_EVENT_FLIP_COMPLETE,
        .length = sizeof(struct drm_page_flip_event),
        .user_data = user_data,
        .tv_sec = now.tv_sec,
        .tv_usec = now.tv_usec,
        .sequence = atomic_fetch_add(&file->flip_sequence, 1, ATOMIC_ACQ_REL),
        .reserved = 0,
    };

    mutex_lock(&file->lock);
    tailq_insert_tail(&file->events, e, link);
    mutex_unlock(&file->lock);

    poll_event_notify(&file->read_event);
}

static errno_t drm_file_read(struct vfs_file* vfile, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_read) {
    struct drm_file* file = vfile->priv;
    *out_read = 0;

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &file->read_event);

    errno_t status = 0;

    mutex_lock(&file->lock);
    while (tailq_empty(&file->events)) {
        if (vfs_file_nonblocking(vfile)) {
            status = EAGAIN;
            break;
        }
        if (poll_table_sleep(&table, &file->lock, nullptr) == EINTR) {
            status = ERESTART;
            break;
        }
    }

    ssize_t total = 0;
    while (!status && !tailq_empty(&file->events)) {
        struct drm_pending_event* e = tailq_first(&file->events);
        if (iovec_iter_len(buffer) < sizeof(e->event)) {
            // Don't split events across two reads.
            if (!total)
                status = EINVAL;
            break;
        }
        size_t copied;
        status = iovec_iter_copy_to(buffer, &e->event, sizeof(e->event), &copied);
        if (status)
            break;
        tailq_remove(&file->events, e, link);
        file->event_space += sizeof(e->event);
        mem_free(e, sizeof(*e));
        total += sizeof(struct drm_page_flip_event);
    }
    mutex_unlock(&file->lock);

    poll_table_fini(&table);

    if (total) {
        *out_read = total;
        return 0;
    }

    return status;
}

static enum poll_flags drm_file_poll(struct vfs_file* vfile, enum poll_flags events, struct poll_table* table) {
    struct drm_file* file = vfile->priv;

    if (events & (POLLIN | POLLRDNORM))
        poll_wait(table, &file->read_event);

    mutex_lock(&file->lock);
    const bool ready = !tailq_empty(&file->events);
    mutex_unlock(&file->lock);

    return ready && (events & (POLLIN | POLLRDNORM)) ? POLLIN | POLLRDNORM : 0;
}

static errno_t drm_file_mmap(
    struct vfs_file* vfile,
    struct vma* vma,
    uintptr_t addr,
    size_t len,
    enum prot_flags prot,
    enum map_flags flags,
    off_t offset,
    uintptr_t* out_addr
) {
    struct drm_file* file = vfile->priv;

    if (!(flags & MAP_SHARED))
        return EINVAL;

    struct drm_gem_object* bo = drm_gem_object_by_offset(file->dev, offset);
    if (!bo)
        return EINVAL;

    // You can only map a buffer you actually have a handle for.
    mutex_lock(&file->lock);
    uint32_t handle;
    const bool allowed = drm_file_find_handle_locked(file, bo, &handle);
    mutex_unlock(&file->lock);

    errno_t status = 0;
    if (!allowed)
        status = EACCES;
    else if (len > ROUND_UP(bo->size, page_size()))
        status = EINVAL;
    else
        status = vma_map(vma, bo->vmo, addr, len, prot, VMA_SHARED, 0);
    drm_gem_object_unref(bo);
    if (status)
        return status;

    *out_addr = addr;
    return 0;
}

static void drm_file_release(struct vfs_file* vfile) {
    struct drm_file* file = vfile->priv;
    struct drm_device* dev = file->dev;

    // Hide the cursor this file left on the screen.
    if (file->cursor_used)
        drm_cursor_clear(dev);

    struct drm_pending_event* e;
    while ((e = tailq_first(&file->events))) {
        tailq_remove(&file->events, e, link);
        mem_free(e, sizeof(*e));
    }

    if (file->active_fb)
        drm_framebuffer_unref(file->active_fb);
    file->active_fb = nullptr;

    void* found;
    uint64_t index;
    while (radix_gang_lookup(&file->handles, 0, 1, &found, &index)) {
        radix_remove(&file->handles, index);
        drm_gem_handle_drop(found);
    }
    radix_destroy(&file->handles);

    // Drop both the file's and the device's reference to each framebuffer.
    vec_foreach(&file->framebuffers, i) {
        struct drm_framebuffer* fb = vec_elem_get(&file->framebuffers, i);
        struct drm_framebuffer* global = nullptr;

        mutex_lock(&dev->lock);
        vec_foreach(&dev->framebuffers, j) {
            if (vec_elem_get(&dev->framebuffers, j) == fb) {
                global = fb;
                vec_remove(&dev->framebuffers, j);
                break;
            }
        }
        mutex_unlock(&dev->lock);

        if (global)
            drm_framebuffer_unref(global);
        drm_framebuffer_unref(fb);
    }
    vec_destroy(&file->framebuffers);

    if (dev->driver->postclose)
        dev->driver->postclose(file);

    if (!file->render) {
        mutex_lock(&dev->lock);
        // Give the screen back to the console once the last client is gone.
        const bool resume = --dev->open_count == 0 && dev->console_suspended;
        if (resume)
            dev->console_suspended = false;
        mutex_unlock(&dev->lock);

        if (resume)
            vt_resume();
    }

    mem_free(file, sizeof(*file));
}

static const struct vfs_file_ops drm_file_ops = {
    .read = drm_file_read,
    .ioctl = drm_file_ioctl,
    .mmap = drm_file_mmap,
    .poll = drm_file_poll,
    .release = drm_file_release,
};

static errno_t drm_chardev_open(struct drm_device* dev, bool render, struct vfs_file* vfile) {
    struct drm_file* file = mem_alloc(sizeof(*file), 0);
    if (!file)
        return ENOMEM;
    file->dev = dev;
    file->render = render;
    mutex_init(&file->lock);
    radix_init(&file->handles);
    file->next_handle = 1;
    vec_init(&file->framebuffers);
    tailq_init(&file->events);
    file->event_space = DRM_EVENT_SPACE;
    poll_event_init(&file->read_event);

    if (dev->driver->open) {
        errno_t status = dev->driver->open(file);
        if (status) {
            mem_free(file, sizeof(*file));
            return status;
        }
    }

    if (!render) {
        mutex_lock(&dev->lock);
        dev->open_count++;
        mutex_unlock(&dev->lock);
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
    atomic_store(&dev->next_id, 1, ATOMIC_RELAXED);
    radix_init(&dev->objects);
    vec_init(&dev->crtcs);
    vec_init(&dev->encoders);
    vec_init(&dev->connectors);
    vec_init(&dev->planes);
    vec_init(&dev->framebuffers);
    radix_init(&dev->names);
    dev->next_name = 1;
    radix_init(&dev->offsets);
    // Start fake mmap offsets at page 1 to keep offset 0 invalid.
    dev->next_offset_page = 1;

    errno_t status = drm_create_standard_properties(dev);
    if (status) {
        drm_dev_free(dev);
        return status;
    }

    *out = dev;
    return 0;
}

void drm_dev_free(struct drm_device* dev) {
    drm_mode_objects_destroy(dev);
    radix_destroy(&dev->objects);
    vec_destroy(&dev->crtcs);
    vec_destroy(&dev->encoders);
    vec_destroy(&dev->connectors);
    vec_destroy(&dev->planes);
    vec_destroy(&dev->framebuffers);
    radix_destroy(&dev->names);
    radix_destroy(&dev->offsets);
    mem_free(dev, sizeof(*dev));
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
