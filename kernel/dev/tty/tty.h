// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/atomic.h>
#include <core/initgraph.h>
#include <core/ringbuf.h>
#include <core/types.h>
#include <dev/char/chardev.h>
#include <fs/poll.h>
#include <proc/signal.h>
#include <sync/mutex.h>
#include <zinnia/termios.h>

constexpr size_t TTY_BUF_SIZE = 4096;
constexpr size_t TTY_NAME_MAX = 32;

struct tty;

struct tty_ops {
    errno_t (*write)(struct tty* tty, const char* buf, size_t len);
    void (*echo)(struct tty* tty, const char* buf, size_t len);
    errno_t (*open)(struct tty* tty, struct vfs_file* file);
    void (*close)(struct tty* tty, struct vfs_file* file);
    errno_t (*ioctl)(struct tty* tty, struct vfs_file* file, uintptr_t request, uintptr_t arg, uintptr_t* out_result);
    void (*destroy)(struct tty* tty);
};

struct sys_node;

struct tty {
    struct chardev dev;
    struct sys_node* sys;
    char name[TTY_NAME_MAX];
    const struct tty_ops* ops;

    mutex_t lock;
    struct __termios termios;
    struct __winsize winsize;
    struct ringbuf read_buf;
    char canon_buf[TTY_BUF_SIZE];
    size_t canon_len;
    size_t eof_pending;
    struct poll_event read_event;
    _Atomic(bool) hung_up;

    pid_t pgrp;
    pid_t session;
};

errno_t tty_init(struct tty* tty, const char* name, const struct tty_ops* ops);
void tty_ref(struct tty* tty);
void tty_unref(struct tty* tty);
errno_t tty_register(struct tty* tty, mode_t mode);
errno_t tty_register_chardev(const char* name, struct chardev* dev, mode_t mode);
errno_t tty_register_in(struct tty* tty, struct sys_node* subsystem, const char* name, mode_t mode);
void tty_unregister(struct tty* tty);
errno_t tty_attach_file(struct tty* tty, struct vfs_file* file);

void tty_input(struct tty* tty, const char* buf, size_t len);
void tty_hangup(struct tty* tty);
void tty_set_winsize(struct tty* tty, const struct __winsize* winsize);
void tty_signal_foreground(struct tty* tty, signal_t sig);
bool tty_is_hung_up(struct tty* tty);
errno_t tty_write_int(uintptr_t arg, int value);

errno_t tty_ioctl(struct tty* tty, struct vfs_file* file, uintptr_t request, uintptr_t arg, uintptr_t* out_result);
void tty_detach_session_locked(struct tty* tty);

INIT_EXTERN(tty_stage);
