// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <fs/ident.h>
#include <fs/vfs.h>
#include <lib/errno.h>
#include <lib/signal.h>

errno_t signalfd_create(sigset_t mask, enum open_flags flags, const struct ident* identity, struct vfs_file** out);
