// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <dev/video/drm/drm.h>
#include <mem/usercopy.h>

static inline errno_t drm_copy_out(uint64_t ptr, const void* src, size_t len) {
    return usercopy_write((__user void*)(uintptr_t)ptr, src, len) ? 0 : EFAULT;
}

static inline errno_t drm_copy_in(void* dst, uint64_t ptr, size_t len) {
    return usercopy_read(dst, (const __user void*)(uintptr_t)ptr, len) ? 0 : EFAULT;
}

errno_t drm_file_ioctl(struct vfs_file* vfile, uintptr_t request, uintptr_t arg, uintptr_t* out_result);
