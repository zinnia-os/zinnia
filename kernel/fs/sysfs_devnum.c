// SPDX-License-Identifier: BSD-3-Clause

#include <core/atomic.h>
#include <core/hashmap.h>
#include <dev/block/blockdev.h>
#include <dev/char/chardev.h>
#include <fs/private.h>
#include <fs/sysfs.h>
#include <sync/mutex.h>
#include <sync/rwlock.h>

static struct rwlock devnum_lock;
static hashmap(dev_t, struct chardev*) chardevs;
static hashmap(dev_t, struct blockdev*) blockdevs;
static _Atomic(uint32_t) next_major = 1;

static mutex_t anon_lock;
static uint32_t anon_major;
static struct sys_idalloc anon_minors;

errno_t sys_idalloc_get(struct sys_idalloc* ids, uint32_t* out) {
    if (!vec_is_empty(&ids->free)) {
        *out = vec_pop(&ids->free);
        return 0;
    }

    if (ids->next == UINT32_MAX)
        return ENOSPC;
    *out = ids->next++;
    return 0;
}

void sys_idalloc_put(struct sys_idalloc* ids, uint32_t id) {
    if (id + 1 == ids->next)
        ids->next--;
    else
        (void)vec_push(&ids->free, id);
}

uint32_t sys_devnum_alloc_major() {
    return atomic_fetch_add(&next_major, 1, ATOMIC_RELAXED);
}

errno_t sys_devnum_alloc_anon(dev_t* out) {
    mutex_lock(&anon_lock);
    if (!anon_major)
        anon_major = sys_devnum_alloc_major();

    uint32_t minor;
    errno_t status = sys_idalloc_get(&anon_minors, &minor);
    if (!status)
        *out = dev_make(anon_major, minor);
    mutex_unlock(&anon_lock);
    return status;
}

void sys_devnum_free_anon(dev_t dev) {
    mutex_lock(&anon_lock);
    if (dev_major(dev) == anon_major)
        sys_idalloc_put(&anon_minors, dev_minor(dev));
    mutex_unlock(&anon_lock);
}

errno_t sys_devnum_register_chr(struct chardev* dev) {
    chardev_ref(dev);

    rwlock_write_lock(&devnum_lock);
    errno_t status = hashmap_insert(&chardevs, dev->dev, dev, hashmap_hash_default, hashmap_eq_default);
    rwlock_write_unlock(&devnum_lock);

    if (status)
        chardev_unref(dev);
    return status;
}

void sys_devnum_unregister_chr(struct chardev* dev) {
    rwlock_write_lock(&devnum_lock);
    const bool removed = hashmap_remove(&chardevs, dev->dev, hashmap_hash_default, hashmap_eq_default);
    rwlock_write_unlock(&devnum_lock);

    if (removed)
        chardev_unref(dev);
}

errno_t sys_chardev_lookup(dev_t dev, struct chardev** out) {
    rwlock_read_lock(&devnum_lock);
    struct chardev** found = hashmap_get(&chardevs, dev, hashmap_hash_default, hashmap_eq_default);
    if (found)
        chardev_ref(*found);
    rwlock_read_unlock(&devnum_lock);

    if (!found)
        return ENXIO;
    *out = *found;
    return 0;
}

errno_t sys_devnum_register_blk(struct blockdev* dev) {
    blockdev_ref(dev);

    rwlock_write_lock(&devnum_lock);
    errno_t status = hashmap_insert(&blockdevs, dev->dev, dev, hashmap_hash_default, hashmap_eq_default);
    rwlock_write_unlock(&devnum_lock);

    if (status)
        blockdev_unref(dev);
    return status;
}

void sys_devnum_unregister_blk(struct blockdev* dev) {
    rwlock_write_lock(&devnum_lock);
    const bool removed = hashmap_remove(&blockdevs, dev->dev, hashmap_hash_default, hashmap_eq_default);
    rwlock_write_unlock(&devnum_lock);

    if (removed)
        blockdev_unref(dev);
}

errno_t sys_blockdev_lookup(dev_t dev, struct blockdev** out) {
    rwlock_read_lock(&devnum_lock);
    struct blockdev** found = hashmap_get(&blockdevs, dev, hashmap_hash_default, hashmap_eq_default);
    if (found)
        blockdev_ref(*found);
    rwlock_read_unlock(&devnum_lock);

    if (!found)
        return ENXIO;
    *out = *found;
    return 0;
}
