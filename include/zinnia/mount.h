/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __ZINNIA_MOUNT_H
#define __ZINNIA_MOUNT_H

#ifdef __cplusplus
extern "C" {
#endif

#define __MNT_RDONLY   (1 << 0)
#define __MNT_NOSUID   (1 << 1)
#define __MNT_NOEXEC   (1 << 2)
#define __MNT_RELATIME (1 << 3)
#define __MNT_NOATIME  (1 << 4)
#define __MNT_REMOUNT  (1 << 5)
#define __MNT_FORCE    (1 << 6)
#define __MNT_MOVE     (1 << 7)

#ifdef __cplusplus
}
#endif

#endif
