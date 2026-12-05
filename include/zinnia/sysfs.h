/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __ZINNIA_SYSFS_H
#define __ZINNIA_SYSFS_H

#include <zinnia/ioctls.h>
#include <zinnia/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SYSFS_U8     1
#define SYSFS_U16    2
#define SYSFS_U32    3
#define SYSFS_U64    4
#define SYSFS_I8     5
#define SYSFS_I16    6
#define SYSFS_I32    7
#define SYSFS_I64    8
#define SYSFS_BOOL   9
#define SYSFS_STRING 10

#define SYSFS_GETTYPE __IOR('S', 0x01, __zn_u32)

#ifdef __cplusplus
}
#endif

#endif
