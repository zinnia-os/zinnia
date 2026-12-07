// SPDX-License-Identifier: BSD-3-Clause

#include <core/atomic.h>
#include <core/percpu.h>
#include <fs/poll.h>
#include <fs/signalfd.h>
#include <fs/vfs.h>
#include <mem/alloc.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <proc/signal.h>

struct signalfd {
    sigset_t mask;
};

static struct __signalfd_siginfo make_siginfo(signal_t sig, const struct sig_info* info) {
    return (struct __signalfd_siginfo){
        .ssi_signo = sig,
        .ssi_errno = info->error,
        .ssi_code = info->code,
        .ssi_pid = info->pid,
        .ssi_uid = info->uid,
        .ssi_status = info->status,
        .ssi_int = (int32_t)info->value,
        .ssi_ptr = info->value,
        .ssi_addr = info->addr,
    };
}

static errno_t signalfd_read(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_read) {
    struct signalfd* sfd = file->priv;
    const size_t entry_size = sizeof(struct __signalfd_siginfo);

    if (iovec_iter_len(buffer) < entry_size)
        return EINVAL;

    struct task* task = percpu_get()->sched.current;
    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &task->process->signals.event);

    errno_t status = 0;
    while (!signal_peek(task, sfd->mask)) {
        if (vfs_file_nonblocking(file)) {
            status = EAGAIN;
            break;
        }

        // A signal we're waiting for also interrupts the wait.
        // Only if that signal is a different one it means we have to let it run.
        if (poll_table_wait(&table, nullptr) == EINTR && !signal_peek(task, sfd->mask)) {
            status = ERESTART;
            break;
        }

        atomic_store(&table.triggered, false, ATOMIC_RELAXED);
    }
    poll_table_fini(&table);
    if (status)
        return status;

    ssize_t written = 0;
    const size_t max_entries = iovec_iter_len(buffer) / entry_size;
    for (size_t i = 0; i < max_entries; i++) {
        struct sig_info info;
        enum signal_queue_kind from;
        const signal_t sig = signal_dequeue_from(task, sfd->mask, &info, &from);
        if (!sig)
            break;

        const struct __signalfd_siginfo entry = make_siginfo(sig, &info);
        size_t copied = 0;
        status = iovec_iter_copy_to(buffer, &entry, entry_size, &copied);

        // The signal is already off the queue, so it goes back where it came from.
        if (status || copied < entry_size) {
            signal_requeue(task, sig, &info, from);
            if (written)
                break;
            return status ? status : EFAULT;
        }
        written += entry_size;
    }

    *out_read = written;
    return 0;
}

static enum poll_flags signalfd_poll(struct vfs_file* file, enum poll_flags events, struct poll_table* table) {
    struct signalfd* sfd = file->priv;
    struct task* task = percpu_get()->sched.current;
    poll_wait(table, &task->process->signals.event);
    return signal_peek(task, sfd->mask) ? POLLIN | POLLRDNORM : 0;
}

static void signalfd_release(struct vfs_file* file) {
    mem_free(file->priv, sizeof(struct signalfd));
}

static const struct vfs_file_ops signalfd_ops = {
    .read = signalfd_read,
    .poll = signalfd_poll,
    .release = signalfd_release,
};

errno_t signalfd_create(sigset_t mask, enum open_flags flags, const struct ident* identity, struct vfs_file** out) {
    struct signalfd* sfd = mem_alloc(sizeof(*sfd), 0);
    if (!sfd)
        return ENOMEM;

    // SIGKILL and SIGSTOP can't be read from a file.
    sfd->mask = mask & ~SIG_UNBLOCKABLE;

    struct vfs_file* file;
    errno_t status = vfs_open_anon(&signalfd_ops, O_RDWR | (flags & O_NONBLOCK), identity, sfd, &file);
    if (status) {
        mem_free(sfd, sizeof(*sfd));
        return status;
    }

    vfs_stream_open(file);
    *out = file;
    return 0;
}
