/* SPDX-License-Identifier: BSD-3-Clause */

#ifndef __ZINNIA_EVENTFD_H
#define __ZINNIA_EVENTFD_H

#include <zinnia/fcntl.h>

#ifdef __cplusplus
extern "C" {
#endif

#define __EFD_SEMAPHORE 1
#define __EFD_CLOEXEC   __O_CLOEXEC
#define __EFD_NONBLOCK  __O_NONBLOCK

#ifdef __cplusplus
}
#endif

#endif
