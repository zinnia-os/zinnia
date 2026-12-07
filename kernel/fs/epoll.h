// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/errno.h>
#include <fs/ident.h>
#include <fs/vfs.h>
#include <stddef.h>
#include <stdint.h>
#include <zinnia/epoll.h>

enum epoll_flags : uint32_t {
    EPOLLIN = __EPOLLIN,
    EPOLLOUT = __EPOLLOUT,
    EPOLLPRI = __EPOLLPRI,
    EPOLLHUP = __EPOLLHUP,
    EPOLLERR = __EPOLLERR,
    EPOLLRDHUP = __EPOLLRDHUP,
    EPOLLMSG = __EPOLLMSG,
    EPOLLRDNORM = __EPOLLRDNORM,
    EPOLLRDBAND = __EPOLLRDBAND,
    EPOLLWRNORM = __EPOLLWRNORM,
    EPOLLWRBAND = __EPOLLWRBAND,
    EPOLLEXCLUSIVE = __EPOLLEXCLUSIVE,
    EPOLLWAKEUP = __EPOLLWAKEUP,
    EPOLLONESHOT = __EPOLLONESHOT,
    EPOLLET = __EPOLLET,
};

enum epoll_ctl_op {
    EPOLL_CTL_ADD = __EPOLL_CTL_ADD,
    EPOLL_CTL_DEL = __EPOLL_CTL_DEL,
    EPOLL_CTL_MOD = __EPOLL_CTL_MOD,
};

errno_t epoll_create(const struct ident* identity, struct vfs_file** out);
bool file_is_epoll(struct vfs_file* file);
errno_t epoll_ctl(
    struct vfs_file* epfile,
    enum epoll_ctl_op op,
    int fd,
    struct vfs_file* target,
    const struct __epoll_event* event
);
errno_t epoll_wait(
    struct vfs_file* epfile,
    struct __epoll_event* events,
    size_t max_events,
    const uint64_t* deadline_ns,
    bool nonblocking,
    size_t* out_count
);
void epoll_file_released(struct vfs_file* file);
