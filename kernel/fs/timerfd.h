// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/errno.h>
#include <fs/ident.h>
#include <fs/vfs.h>
#include <stdint.h>

errno_t timerfd_create(bool realtime, enum open_flags flags, const struct ident* identity, struct vfs_file** out);
bool file_is_timerfd(struct vfs_file* file);
void timerfd_settime(
    struct vfs_file* file,
    bool absolute,
    uint64_t value,
    uint64_t interval,
    uint64_t* out_old_value,
    uint64_t* out_old_interval
);
void timerfd_gettime(struct vfs_file* file, uint64_t* out_value, uint64_t* out_interval);
