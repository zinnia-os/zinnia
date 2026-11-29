// SPDX-License-Identifier: BSD-3-Clause

#include <fs/epoll.h>
#include <fs/poll.h>
#include <fs/vfs.h>
#include <lib/atomic.h>
#include <lib/clock.h>
#include <lib/mutex.h>
#include <lib/spin.h>
#include <lib/tailq.h>
#include <lib/tunable.h>
#include <mem/alloc.h>

static _Atomic(uint32_t) epoll_max_nest = 4;

TUNABLE("epoll_max_nest", &epoll_max_nest, 1, 16, nullptr);

struct epoll {
    tailq_head(struct epoll_item) items;
    struct spinlock ready_lock;
    tailq_head(struct epoll_item) ready;
    size_t ready_count;
    struct poll_event wait_event;
};

struct epoll_item {
    struct epoll* ep;
    struct vfs_file* file;
    int fd;
    enum epoll_flags events;
    uint64_t data;
    bool disabled;
    bool queued;
    struct poll_table table;
    tailq_link(struct epoll_item) ep_link;
    tailq_link(struct epoll_item) file_link;
    tailq_link(struct epoll_item) ready_link;
};

static mutex_t epoll_lock;

static const struct vfs_file_ops epoll_ops;

static enum poll_flags poll_mask(enum epoll_flags events) {
    return (events & 0x7FF) & ~EPOLLMSG;
}

static void queue_locked(struct epoll* ep, struct epoll_item* item) {
    if (item->queued || item->disabled)
        return;
    tailq_insert_tail(&ep->ready, item, ready_link);
    item->queued = true;
    ep->ready_count++;
}

static void dequeue_locked(struct epoll* ep, struct epoll_item* item) {
    if (!item->queued)
        return;
    tailq_remove(&ep->ready, item, ready_link);
    item->queued = false;
    ep->ready_count--;
}

static void item_notify(struct poll_table* table) {
    struct epoll_item* item = containerof(table, struct epoll_item, table);
    struct epoll* ep = item->ep;
    spin_lock(&ep->ready_lock);
    queue_locked(ep, item);
    spin_unlock(&ep->ready_lock);
    poll_event_notify(&ep->wait_event);
}

static errno_t item_arm(struct epoll_item* item) {
    poll_table_init_callback(&item->table, item_notify);
    const enum poll_flags revents = vfs_poll(item->file, poll_mask(item->events), &item->table);
    if (item->table.error) {
        poll_table_fini(&item->table);
        return item->table.error;
    }
    if (revents & item->events)
        item_notify(&item->table);
    return 0;
}

static void item_disarm(struct epoll_item* item) {
    poll_table_fini(&item->table);
    spin_lock(&item->ep->ready_lock);
    dequeue_locked(item->ep, item);
    spin_unlock(&item->ep->ready_lock);
}

static void item_destroy(struct epoll_item* item) {
    item_disarm(item);
    tailq_remove(&item->ep->items, item, ep_link);
    tailq_remove(&item->file->epoll_items, item, file_link);
    mem_free(item, sizeof(*item));
}

static struct epoll_item* item_find(struct epoll* ep, struct vfs_file* file, int fd) {
    for (struct epoll_item* item = tailq_first(&ep->items); item; item = tailq_next(item, ep_link)) {
        if (item->file == file && item->fd == fd)
            return item;
    }
    return nullptr;
}

static errno_t check_no_loop(struct epoll* ep, struct vfs_file* file, size_t depth) {
    if (file->ops != &epoll_ops)
        return 0;
    struct epoll* child = file->priv;
    if (child == ep || depth == 0)
        return ELOOP;
    for (struct epoll_item* item = tailq_first(&child->items); item; item = tailq_next(item, ep_link)) {
        errno_t status = check_no_loop(ep, item->file, depth - 1);
        if (status)
            return status;
    }
    return 0;
}

errno_t epoll_ctl(
    struct vfs_file* epfile,
    enum epoll_ctl_op op,
    int fd,
    struct vfs_file* target,
    const struct __epoll_event* event
) {
    struct epoll* ep = epfile->priv;
    if (epfile == target)
        return EINVAL;

    errno_t status = 0;
    mutex_lock(&epoll_lock);
    struct epoll_item* item = item_find(ep, target, fd);
    switch (op) {
    case EPOLL_CTL_ADD:
        // Add a new item for `target`.
        if (item) {
            status = EEXIST;
            break;
        }
        status = check_no_loop(ep, target, atomic_load(&epoll_max_nest, ATOMIC_RELAXED));
        if (status)
            break;

        item = mem_alloc(sizeof(*item), 0);
        if (!item) {
            status = ENOMEM;
            break;
        }
        item->ep = ep;
        item->file = target;
        item->fd = fd;
        item->events = event->events | EPOLLERR | EPOLLHUP;
        item->data = event->data.u64;

        status = item_arm(item);
        if (status) {
            mem_free(item, sizeof(*item));
            break;
        }
        tailq_insert_tail(&ep->items, item, ep_link);
        tailq_insert_tail(&target->epoll_items, item, file_link);
        break;
    case EPOLL_CTL_MOD:
        // Rearm the item with the new events.
        if (!item) {
            status = ENOENT;
            break;
        }
        item_disarm(item);
        item->events = event->events | EPOLLERR | EPOLLHUP;
        item->data = event->data.u64;
        item->disabled = false;
        status = item_arm(item);
        if (status) {
            tailq_remove(&ep->items, item, ep_link);
            tailq_remove(&target->epoll_items, item, file_link);
            mem_free(item, sizeof(*item));
        }
        break;
    case EPOLL_CTL_DEL:
        if (item)
            item_destroy(item);
        status = item ? 0 : ENOENT;
        break;
    default:
        status = EINVAL;
        break;
    }
    mutex_unlock(&epoll_lock);

    if (!status)
        poll_event_notify(&ep->wait_event);
    return status;
}

errno_t epoll_wait(
    struct vfs_file* epfile,
    struct __epoll_event* events,
    size_t max_events,
    const uint64_t* deadline_ns,
    bool nonblocking,
    size_t* out_count
) {
    struct epoll* ep = epfile->priv;
    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &ep->wait_event);

    errno_t status = 0;
    size_t count;
    while (true) {
        atomic_store(&table.triggered, false, ATOMIC_RELAXED);

        // Collect ready events.
        count = 0;
        mutex_lock(&epoll_lock);
        spin_lock(&ep->ready_lock);
        size_t budget = ep->ready_count;
        spin_unlock(&ep->ready_lock);
        while (count < max_events && budget--) {
            spin_lock(&ep->ready_lock);
            struct epoll_item* item = tailq_first(&ep->ready);
            if (item)
                dequeue_locked(ep, item);
            spin_unlock(&ep->ready_lock);
            if (!item)
                break;

            const enum epoll_flags revents = vfs_poll(item->file, poll_mask(item->events), nullptr) & item->events;
            if (!revents)
                continue;
            events[count++] = (struct __epoll_event){.events = revents, .data.u64 = item->data};

            spin_lock(&ep->ready_lock);
            if (item->events & EPOLLONESHOT)
                item->disabled = true;
            else if (!(item->events & EPOLLET))
                queue_locked(ep, item);
            spin_unlock(&ep->ready_lock);
        }
        mutex_unlock(&epoll_lock);

        if (count || nonblocking || (deadline_ns && clock_get_elapsed_ns() >= *deadline_ns))
            break;
        status = poll_table_wait(&table, deadline_ns);
        if (status == EINTR)
            break;
        status = 0;
    }
    poll_table_fini(&table);

    *out_count = count;
    return status;
}

void epoll_file_released(struct vfs_file* file) {
    if (tailq_empty(&file->epoll_items))
        return;

    mutex_lock(&epoll_lock);
    struct epoll_item* item;
    while ((item = tailq_first(&file->epoll_items)))
        item_destroy(item);
    mutex_unlock(&epoll_lock);
}

bool file_is_epoll(struct vfs_file* file) {
    return file->ops == &epoll_ops;
}

static enum poll_flags epoll_poll(struct vfs_file* file, enum poll_flags events, struct poll_table* table) {
    struct epoll* ep = file->priv;
    poll_wait(table, &ep->wait_event);

    spin_lock(&ep->ready_lock);
    const bool ready = !tailq_empty(&ep->ready);
    spin_unlock(&ep->ready_lock);
    return ready ? POLLIN | POLLRDNORM : 0;
}

static void epoll_release(struct vfs_file* file) {
    struct epoll* ep = file->priv;
    mutex_lock(&epoll_lock);
    struct epoll_item* item;
    while ((item = tailq_first(&ep->items)))
        item_destroy(item);
    mutex_unlock(&epoll_lock);
    mem_free(ep, sizeof(*ep));
}

static const struct vfs_file_ops epoll_ops = {
    .poll = epoll_poll,
    .release = epoll_release,
};

errno_t epoll_create(const struct ident* identity, struct vfs_file** out) {
    struct epoll* ep = mem_alloc(sizeof(*ep), 0);
    if (!ep)
        return ENOMEM;
    tailq_init(&ep->items);
    spin_init(&ep->ready_lock);
    tailq_init(&ep->ready);
    poll_event_init(&ep->wait_event);

    struct vfs_node* node;
    errno_t status = vfs_create_anon_inode(&epoll_ops, VNODE_ANONYMOUS, 0600, identity, &node);
    if (status) {
        mem_free(ep, sizeof(*ep));
        return status;
    }

    struct vfs_file* file;
    status = vfs_file_new(node, nullptr, O_RDWR, &file);
    vfs_node_unref(node);
    if (status) {
        mem_free(ep, sizeof(*ep));
        return status;
    }
    vfs_stream_open(file);

    file->priv = ep;
    *out = file;
    return 0;
}
