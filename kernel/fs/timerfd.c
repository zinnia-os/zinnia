// SPDX-License-Identifier: BSD-3-Clause

#include <core/atomic.h>
#include <core/clock.h>
#include <core/timer.h>
#include <core/utils.h>
#include <fs/poll.h>
#include <fs/timerfd.h>
#include <fs/vfs.h>
#include <mem/alloc.h>
#include <sync/spin.h>
#include <stdckdint.h>

struct timerfd {
    struct spinlock lock;
    struct timer timer;
    bool realtime;
    uint64_t interval;
    uint64_t deadline;
    uint64_t expirations;
    struct poll_event event;
};

static const struct vfs_file_ops timerfd_ops;

static uint64_t add_saturating(uint64_t a, uint64_t b) {
    uint64_t sum;
    return ckd_add(&sum, a, b) ? UINT64_MAX : sum;
}

static void timerfd_fn(struct timer* timer) {
    struct timerfd* tfd = containerof(timer, struct timerfd, timer);
    const uint64_t now = clock_get_elapsed_ns();

    spin_lock(&tfd->lock);
    // The timer might have been disarmed or moved since it fired, there's nothing to count.
    if (!tfd->deadline || tfd->deadline > now) {
        spin_unlock(&tfd->lock);
        return;
    }

    uint64_t count = 1;
    if (tfd->interval) {
        // We might be late by several intervals.
        const uint64_t missed = (now - tfd->deadline) / tfd->interval;
        count += missed;

        uint64_t next;
        // Check overflows.
        if (ckd_mul(&next, missed + 1, tfd->interval) || ckd_add(&next, next, tfd->deadline)) {
            tfd->deadline = 0;
        } else {
            tfd->deadline = next;
            timer_arm(&tfd->timer, next);
        }
    } else {
        tfd->deadline = 0;
    }
    tfd->expirations = add_saturating(tfd->expirations, count);
    spin_unlock(&tfd->lock);

    poll_event_notify(&tfd->event);
}

static errno_t timerfd_read(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_read) {
    struct timerfd* tfd = file->priv;
    if (iovec_iter_len(buffer) < sizeof(uint64_t))
        return EINVAL;

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &tfd->event);

    errno_t status = 0;
    uint64_t count;
    while (true) {
        spin_lock(&tfd->lock);
        // Reading takes all expirations at once and resets the counter.
        count = tfd->expirations;
        tfd->expirations = 0;
        spin_unlock(&tfd->lock);
        if (count)
            break;
        if (vfs_file_nonblocking(file)) {
            status = EAGAIN;
            break;
        }
        if (poll_table_wait(&table, nullptr) == EINTR) {
            status = ERESTART;
            break;
        }
        atomic_store(&table.triggered, false, ATOMIC_RELAXED);
    }
    poll_table_fini(&table);
    if (status)
        return status;

    size_t copied;
    status = iovec_iter_copy_to(buffer, &count, sizeof(count), &copied);
    *out_read = copied;
    return status;
}

static errno_t timerfd_write(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_written) {
    return EINVAL;
}

static enum poll_flags timerfd_poll(struct vfs_file* file, enum poll_flags events, struct poll_table* table) {
    struct timerfd* tfd = file->priv;
    poll_wait(table, &tfd->event);

    spin_lock(&tfd->lock);
    const bool ready = tfd->expirations != 0;
    spin_unlock(&tfd->lock);
    return ready ? POLLIN | POLLRDNORM : 0;
}

static void timerfd_release(struct vfs_file* file) {
    struct timerfd* tfd = file->priv;

    spin_lock(&tfd->lock);
    // A callback that's still running can't arm the timer again without a deadline.
    tfd->deadline = 0;
    spin_unlock(&tfd->lock);

    // Wait for it to finish before we free anything.
    timer_cancel(&tfd->timer);
    mem_free(tfd, sizeof(*tfd));
}

static const struct vfs_file_ops timerfd_ops = {
    .read = timerfd_read,
    .write = timerfd_write,
    .poll = timerfd_poll,
    .release = timerfd_release,
};

errno_t timerfd_create(bool realtime, enum open_flags flags, const struct ident* identity, struct vfs_file** out) {
    struct timerfd* tfd = mem_alloc(sizeof(*tfd), 0);
    if (!tfd)
        return ENOMEM;
    spin_init(&tfd->lock);
    timer_init(&tfd->timer, timerfd_fn);
    tfd->realtime = realtime;
    poll_event_init(&tfd->event);

    struct vfs_file* file;
    errno_t status = vfs_open_anon(&timerfd_ops, O_RDWR | (flags & O_NONBLOCK), identity, tfd, &file);
    if (status) {
        mem_free(tfd, sizeof(*tfd));
        return status;
    }

    vfs_stream_open(file);
    *out = file;
    return 0;
}

bool file_is_timerfd(struct vfs_file* file) {
    return file->ops == &timerfd_ops;
}

static uint64_t remaining_locked(struct timerfd* tfd, uint64_t now) {
    if (!tfd->deadline)
        return 0;

    // An expired timer that hasn't been handled yet still counts as armed.
    return tfd->deadline > now ? tfd->deadline - now : 1;
}

static uint64_t to_deadline(struct timerfd* tfd, bool absolute, uint64_t value, uint64_t now) {
    if (!absolute)
        return add_saturating(now, value);
    if (!tfd->realtime)
        return MAX(value, 1);

    const uint64_t wall = clock_get_realtime_ns();
    return value <= wall ? MAX(now, 1) : add_saturating(now, value - wall);
}

void timerfd_settime(
    struct vfs_file* file,
    bool absolute,
    uint64_t value,
    uint64_t interval,
    uint64_t* out_old_value,
    uint64_t* out_old_interval
) {
    struct timerfd* tfd = file->priv;
    const uint64_t now = clock_get_elapsed_ns();

    spin_lock(&tfd->lock);
    *out_old_value = remaining_locked(tfd, now);
    *out_old_interval = tfd->interval;

    tfd->interval = interval;
    tfd->expirations = 0;
    tfd->deadline = value ? to_deadline(tfd, absolute, value, now) : 0;
    if (tfd->deadline)
        timer_arm(&tfd->timer, tfd->deadline);
    spin_unlock(&tfd->lock);

    poll_event_notify(&tfd->event);
}

void timerfd_gettime(struct vfs_file* file, uint64_t* out_value, uint64_t* out_interval) {
    struct timerfd* tfd = file->priv;
    const uint64_t now = clock_get_elapsed_ns();

    spin_lock(&tfd->lock);
    *out_value = remaining_locked(tfd, now);
    *out_interval = tfd->interval;
    spin_unlock(&tfd->lock);
}
