// SPDX-License-Identifier: BSD-3-Clause

#include <fs/poll.h>
#include <lib/assert.h>
#include <lib/errno.h>
#include <lib/initgraph.h>
#include <lib/iovec.h>
#include <lib/mutex.h>
#include <lib/tailq.h>
#include <lib/utils.h>
#include <mem/alloc.h>
#include <net/socket.h>
#include <stddef.h>
#include <stdint.h>

constexpr size_t UNIX_STREAM_CHUNK = 0x10000;

enum unix_state : uint8_t {
    UNIX_IDLE,
    UNIX_CONNECTED,
    UNIX_CLOSED,
};

struct unix_record {
    tailq_link(struct unix_record) link;
    size_t len;
    size_t offset;
    uint8_t data[];
};

struct unix_waiter {
    tailq_link(struct unix_waiter) link;
    struct socket* sock;
};

struct unix_sock {
    mutex_t lock;
    struct socket* sock;
    enum unix_state state;

    struct socket* peer;
    bool peer_closed;
    enum shutdown_flags shutdown;

    tailq_head(struct unix_record) records;
    size_t queued;

    struct poll_event read_event;
    struct poll_event write_event;
    tailq_head(struct unix_waiter) waiters;
};

constexpr size_t UNIX_RECORD_OVERHEAD = sizeof(struct unix_record);

static const struct socket_ops unix_ops;

static struct unix_sock* unix_of(struct socket* sock) {
    return sock->priv;
}

static bool connection_oriented(struct socket* sock) {
    return sock->type != SOCK_DGRAM;
}

static size_t record_charge(size_t len) {
    return len + UNIX_RECORD_OVERHEAD;
}

static void record_free(struct unix_record* rec) {
    mem_free(rec, sizeof(*rec) + rec->len);
}

static bool add_waiter(struct unix_sock* them, struct socket* sock) {
    // This sender might already be on the list from an earlier try.
    for (struct unix_waiter* w = tailq_first(&them->waiters); w; w = tailq_next(w, link)) {
        if (w->sock == sock)
            return true;
    }

    struct unix_waiter* w = mem_alloc(sizeof(*w), 0);
    if (!w)
        return false;

    socket_ref(sock);
    w->sock = sock;
    tailq_insert_tail(&them->waiters, w, link);
    return true;
}

static struct unix_waiter* detach_waiters(struct unix_sock* us) {
    struct unix_waiter* first = tailq_first(&us->waiters);
    tailq_init(&us->waiters);
    return first;
}

static void wake_waiters(struct unix_waiter* w) {
    while (w) {
        struct unix_waiter* next = tailq_next(w, link);
        poll_event_notify(&unix_of(w->sock)->write_event);
        socket_unref(w->sock);
        mem_free(w, sizeof(*w));
        w = next;
    }
}

static errno_t unix_new(enum sock_type type, int protocol, struct socket** out) {
    struct unix_sock* us = mem_alloc(sizeof(*us), 0);
    if (!us)
        return ENOMEM;

    mutex_init(&us->lock);
    us->state = UNIX_IDLE;
    tailq_init(&us->records);
    tailq_init(&us->waiters);
    poll_event_init(&us->read_event);
    poll_event_init(&us->write_event);

    struct socket* sock;
    errno_t status = socket_alloc(AF_UNIX, type, protocol, &unix_ops, us, &sock);
    if (status) {
        mem_free(us, sizeof(*us));
        return status;
    }

    us->sock = sock;
    *out = sock;
    return 0;
}

static errno_t check_type(enum sock_type type, int protocol) {
    if (protocol != 0 && protocol != AF_UNIX)
        return EPROTONOSUPPORT;

    switch (type) {
    case SOCK_STREAM:
    case SOCK_DGRAM:
    case SOCK_SEQPACKET:
        return 0;
    default:
        return ESOCKTNOSUPPORT;
    }
}

static errno_t unix_create(enum sock_type type, int protocol, struct socket** out) {
    errno_t status = check_type(type, protocol);
    if (status)
        return status;

    return unix_new(type, protocol, out);
}

static errno_t unix_create_pair(enum sock_type type, int protocol, struct socket** out_a, struct socket** out_b) {
    errno_t status = check_type(type, protocol);
    if (status)
        return status;

    struct socket* a;
    struct socket* b;
    status = unix_new(type, protocol, &a);
    if (status)
        return status;

    status = unix_new(type, protocol, &b);
    if (status) {
        socket_release(a);
        return status;
    }

    struct unix_sock* ua = unix_of(a);
    struct unix_sock* ub = unix_of(b);
    socket_ref(b);
    ua->peer = b;
    socket_ref(a);
    ub->peer = a;
    if (connection_oriented(a)) {
        ua->state = UNIX_CONNECTED;
        ub->state = UNIX_CONNECTED;
    }

    *out_a = a;
    *out_b = b;
    return 0;
}

static errno_t get_target(struct socket* sock, struct socket_msg* msg, struct socket** out) {
    struct unix_sock* us = unix_of(sock);
    const bool named = msg->name && msg->name_len;

    errno_t status = 0;
    struct socket* target = nullptr;

    mutex_lock(&us->lock);
    if (connection_oriented(sock)) {
        if (sock->type == SOCK_STREAM && named)
            status = us->state == UNIX_CONNECTED ? EISCONN : EOPNOTSUPP;
        else if (us->state != UNIX_CONNECTED)
            status = ENOTCONN;
        else if (us->shutdown & SHUT_WR)
            status = EPIPE;
        else
            target = us->peer;
    } else if (us->shutdown & SHUT_WR) {
        status = EPIPE;
    } else if (named) {
        // TODO: Resolve the destination address once sockets can be bound.
        status = EOPNOTSUPP;
    } else {
        target = us->peer;
        if (!target)
            status = ENOTCONN;
    }
    if (target)
        socket_ref(target);
    mutex_unlock(&us->lock);

    *out = target;
    return status;
}

static errno_t check_receiver(struct socket* sock, struct unix_sock* them) {
    if (them->state == UNIX_CLOSED)
        return connection_oriented(sock) ? EPIPE : ECONNREFUSED;
    if (them->shutdown & SHUT_RD)
        return EPIPE;
    // Connected datagram sockets only accept data from their peer.
    if (!connection_oriented(sock) && them->peer && them->peer != sock)
        return EPERM;
    return 0;
}

static errno_t enqueue(struct unix_sock* them, struct socket_msg* msg, size_t len) {
    struct unix_record* rec = mem_alloc(sizeof(*rec) + len, ALLOC_NOZERO);
    if (!rec)
        return ENOBUFS;

    size_t copied = 0;
    errno_t status = len ? iovec_iter_copy_from(msg->iter, rec->data, len, &copied) : 0;
    if (!status && copied != len)
        status = EFAULT;
    if (status) {
        mem_free(rec, sizeof(*rec) + len);
        return status;
    }

    rec->len = len;
    rec->offset = 0;

    tailq_insert_tail(&them->records, rec, link);
    // Count the record header too, or lots of tiny records would never fill up the buffer.
    them->queued += record_charge(len);
    poll_event_notify(&them->read_event);
    return 0;
}

static errno_t send_stream(struct socket* sock, struct socket* target, struct socket_msg* msg, size_t* out_sent) {
    struct unix_sock* us = unix_of(sock);
    struct unix_sock* them = unix_of(target);
    const size_t total = iovec_iter_len(msg->iter);
    const bool nonblock = msg->flags & MSG_DONTWAIT;
    uint64_t storage;
    const uint64_t* deadline = socket_deadline(sock, true, &storage);

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &us->write_event);

    errno_t status = 0;
    size_t sent = 0;
    while (sent < total) {
        bool queued = false;

        mutex_lock(&them->lock);
        status = check_receiver(sock, them);
        if (!status) {
            const size_t limit = socket_rcvbuf(target);
            const size_t space = limit > them->queued ? limit - them->queued : 0;
            if (space > UNIX_RECORD_OVERHEAD) {
                const size_t chunk = MIN(total - sent, MIN(space - UNIX_RECORD_OVERHEAD, UNIX_STREAM_CHUNK));
                status = enqueue(them, msg, chunk);
                if (!status) {
                    sent += chunk;
                    queued = true;
                }
            } else if (!nonblock && !add_waiter(them, sock)) {
                status = ENOBUFS;
            }
        }
        mutex_unlock(&them->lock);

        if (status)
            break;
        if (queued)
            continue;
        if (nonblock) {
            status = EAGAIN;
            break;
        }
        status = socket_wait_unlocked(&table, deadline);
        if (status)
            break;
    }
    poll_table_fini(&table);

    // We managed to send something.
    // That counts as a short write, not an error.
    *out_sent = sent;
    return sent ? 0 : status;
}

static errno_t send_record(struct socket* sock, struct socket* target, struct socket_msg* msg, size_t* out_sent) {
    struct unix_sock* us = unix_of(sock);
    struct unix_sock* them = unix_of(target);
    const size_t len = iovec_iter_len(msg->iter);
    const bool nonblock = msg->flags & MSG_DONTWAIT;
    uint64_t storage;
    const uint64_t* deadline = socket_deadline(sock, true, &storage);

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &us->write_event);

    errno_t status = 0;
    while (true) {
        bool queued = false;

        mutex_lock(&them->lock);
        status = check_receiver(sock, them);
        if (!status) {
            const size_t limit = socket_rcvbuf(target);
            // This record is bigger than the whole buffer, waiting for space won't help.
            if (len > limit - UNIX_RECORD_OVERHEAD) {
                status = EMSGSIZE;
            } else if (them->queued + record_charge(len) <= limit) {
                status = enqueue(them, msg, len);
                queued = !status;
            } else if (!nonblock && !add_waiter(them, sock)) {
                status = ENOBUFS;
            }
        }
        mutex_unlock(&them->lock);

        if (status || queued)
            break;
        if (nonblock) {
            status = EAGAIN;
            break;
        }
        status = socket_wait_unlocked(&table, deadline);
        if (status)
            break;
    }
    poll_table_fini(&table);

    if (!status)
        *out_sent = len;
    return status;
}

static errno_t unix_sendmsg(struct socket* sock, struct socket_msg* msg, size_t* out_sent) {
    *out_sent = 0;
    if (msg->flags & MSG_OOB)
        return EOPNOTSUPP;

    // TODO: Pass SCM_RIGHTS and SCM_CREDENTIALS control messages.
    struct socket* target = nullptr;
    errno_t status = get_target(sock, msg, &target);
    if (!status) {
        if (sock->type == SOCK_STREAM)
            status = send_stream(sock, target, msg, out_sent);
        else
            status = send_record(sock, target, msg, out_sent);
    }

    if (target)
        socket_unref(target);
    if (status == EPIPE)
        socket_send_sigpipe(msg->flags);
    return status;
}

static void consume_stream_locked(struct unix_sock* us, struct unix_record** rec, size_t* off, size_t done, bool peek) {
    // When peeking, the data has to stay in the queue.
    *off += done;
    if (!peek) {
        (*rec)->offset = *off;
        us->queued -= done;
    }
    if (*off < (*rec)->len)
        return;

    struct unix_record* next = tailq_next(*rec, link);
    if (!peek) {
        tailq_remove(&us->records, *rec, link);
        us->queued -= UNIX_RECORD_OVERHEAD;
        record_free(*rec);
    }
    *rec = next;
    *off = 0;
}

static errno_t recv_stream(struct socket* sock, struct socket_msg* msg, size_t* out_received) {
    struct unix_sock* us = unix_of(sock);
    const size_t want = iovec_iter_len(msg->iter);
    const bool peek = msg->flags & MSG_PEEK;
    const bool waitall = (msg->flags & MSG_WAITALL) && !peek;
    const bool nonblock = msg->flags & MSG_DONTWAIT;
    uint64_t storage;
    const uint64_t* deadline = socket_deadline(sock, false, &storage);

    struct unix_waiter* waiters = nullptr;
    size_t copied = 0;

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &us->read_event);

    errno_t status = 0;

    mutex_lock(&us->lock);
    if (us->state != UNIX_CONNECTED)
        status = ENOTCONN;

    struct unix_record* rec = tailq_first(&us->records);
    size_t off = rec ? rec->offset : 0;
    while (!status && copied < want) {
        if (!rec) {
            // Return what we have so far, unless the caller asked for MSG_WAITALL.
            if (copied && !waitall)
                break;
            if ((us->shutdown & SHUT_RD) || us->peer_closed)
                break;
            if (nonblock) {
                if (!copied)
                    status = EAGAIN;
                break;
            }

            status = socket_wait(&table, &us->lock, deadline);
            if (status) {
                if (copied)
                    status = 0;
                break;
            }
            rec = tailq_first(&us->records);
            off = rec ? rec->offset : 0;
            continue;
        }

        size_t done = 0;
        status = iovec_iter_copy_to(msg->iter, rec->data + off, MIN(rec->len - off, want - copied), &done);
        if (status && !copied && !done && !peek)
            break;

        copied += done;
        consume_stream_locked(us, &rec, &off, done, peek);
        if (status) {
            status = 0;
            break;
        }
    }

    // There's room in the queue again, wake up anyone who's waiting to send.
    if (!peek && copied)
        waiters = detach_waiters(us);
    mutex_unlock(&us->lock);

    poll_table_fini(&table);
    wake_waiters(waiters);

    if (!status)
        *out_received = copied;
    return status;
}

static errno_t recv_record(struct socket* sock, struct socket_msg* msg, size_t* out_received) {
    struct unix_sock* us = unix_of(sock);
    const size_t want = iovec_iter_len(msg->iter);
    const bool peek = msg->flags & MSG_PEEK;
    const bool nonblock = msg->flags & MSG_DONTWAIT;
    uint64_t storage;
    const uint64_t* deadline = socket_deadline(sock, false, &storage);

    struct unix_waiter* waiters = nullptr;
    size_t copied = 0;
    size_t len = 0;

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &us->read_event);

    errno_t status = 0;
    struct unix_record* rec = nullptr;

    mutex_lock(&us->lock);
    while (true) {
        if (connection_oriented(sock) && us->state != UNIX_CONNECTED) {
            status = ENOTCONN;
            break;
        }
        rec = tailq_first(&us->records);
        if (rec || (us->shutdown & SHUT_RD) || us->peer_closed)
            break;
        if (nonblock) {
            status = EAGAIN;
            break;
        }
        status = socket_wait(&table, &us->lock, deadline);
        if (status)
            break;
    }

    if (!status && rec) {
        len = rec->len;
        status = iovec_iter_copy_to(msg->iter, rec->data, MIN(len, want), &copied);
        if (!status) {
            if (len > want)
                msg->out_flags |= MSG_TRUNC;
            if (!peek) {
                tailq_remove(&us->records, rec, link);
                us->queued -= record_charge(len);
                record_free(rec);
                waiters = detach_waiters(us);
            }
        }
    }
    mutex_unlock(&us->lock);

    poll_table_fini(&table);
    wake_waiters(waiters);

    // With MSG_TRUNC the caller wants to know how long the record really was.
    if (!status)
        *out_received = (msg->flags & MSG_TRUNC) ? len : copied;
    return status;
}

static errno_t unix_recvmsg(struct socket* sock, struct socket_msg* msg, size_t* out_received) {
    *out_received = 0;
    if (msg->flags & MSG_OOB)
        return EOPNOTSUPP;

    // TODO: Deliver the sender address and SCM_RIGHTS and SCM_CREDENTIALS control messages.
    msg->control_len = 0;
    if (sock->type == SOCK_STREAM)
        return recv_stream(sock, msg, out_received);
    return recv_record(sock, msg, out_received);
}

static errno_t unix_shutdown(struct socket* sock, enum shutdown_flags how) {
    struct unix_sock* us = unix_of(sock);
    if (!how || (how & ~SHUT_RDWR))
        return EINVAL;

    errno_t status = 0;
    struct socket* peer = nullptr;
    struct unix_waiter* waiters = nullptr;

    mutex_lock(&us->lock);
    if (connection_oriented(sock) && us->state != UNIX_CONNECTED) {
        status = ENOTCONN;
    } else {
        us->shutdown |= how;
        if (how & SHUT_RD)
            waiters = detach_waiters(us);
        if (connection_oriented(sock) && us->peer) {
            peer = us->peer;
            socket_ref(peer);
        }
    }
    mutex_unlock(&us->lock);

    if (status)
        return status;

    wake_waiters(waiters);
    poll_event_notify(&us->read_event);
    poll_event_notify(&us->write_event);

    if (peer) {
        struct unix_sock* them = unix_of(peer);
        // Shutting down our read side also stops the peer from writing to us, and vice versa.
        enum shutdown_flags mirror = 0;
        if (how & SHUT_RD)
            mirror |= SHUT_WR;
        if (how & SHUT_WR)
            mirror |= SHUT_RD;

        mutex_lock(&them->lock);
        them->shutdown |= mirror;
        waiters = (mirror & SHUT_RD) ? detach_waiters(them) : nullptr;
        mutex_unlock(&them->lock);

        wake_waiters(waiters);
        poll_event_notify(&them->read_event);
        poll_event_notify(&them->write_event);
        socket_unref(peer);
    }

    return 0;
}

static errno_t unix_getsockname(struct socket* sock, struct __sockaddr_storage* out, size_t* out_len) {
    // TODO: Report the bound address once sockets can be bound.
    out->ss_family = AF_UNIX;
    *out_len = sizeof(__sa_family_t);
    return 0;
}

static errno_t unix_getpeername(struct socket* sock, struct __sockaddr_storage* out, size_t* out_len) {
    struct unix_sock* us = unix_of(sock);

    mutex_lock(&us->lock);
    struct socket* peer = us->peer;
    if (connection_oriented(sock) && us->state != UNIX_CONNECTED)
        peer = nullptr;
    if (peer)
        socket_ref(peer);
    mutex_unlock(&us->lock);

    if (!peer)
        return ENOTCONN;

    errno_t status = unix_getsockname(peer, out, out_len);
    socket_unref(peer);
    return status;
}

static bool peer_writable(struct socket* sock, struct socket* peer, bool wait) {
    struct unix_sock* them = unix_of(peer);

    mutex_lock(&them->lock);
    bool writable = them->state == UNIX_CLOSED || (them->shutdown & SHUT_RD) ||
        them->queued + UNIX_RECORD_OVERHEAD < socket_rcvbuf(peer);
    // If we can't get on the wait list, say we're writable rather than letting poll sleep forever.
    if (!writable && wait && !add_waiter(them, sock))
        writable = true;
    mutex_unlock(&them->lock);

    return writable;
}

static bool poll_data_locked(struct socket* sock, struct unix_sock* us, enum poll_flags* revents) {
    const bool read_shut = us->shutdown & SHUT_RD;
    const bool write_shut = us->shutdown & SHUT_WR;

    if (!tailq_empty(&us->records))
        *revents |= POLLIN | POLLRDNORM;
    if (read_shut)
        *revents |= POLLIN | POLLRDNORM | POLLRDHUP;

    if (!connection_oriented(sock)) {
        if (us->peer && !write_shut)
            return true;
        *revents |= POLLOUT | POLLWRNORM;
        return false;
    }

    if (us->state != UNIX_CONNECTED) {
        *revents |= POLLOUT | POLLWRNORM;
        return false;
    }

    if (us->peer_closed || (read_shut && write_shut))
        *revents |= POLLHUP;
    if (us->peer_closed)
        *revents |= POLLIN | POLLRDNORM | POLLRDHUP;
    if (write_shut && us->peer_closed)
        *revents |= POLLERR;
    if (!write_shut && !us->peer_closed)
        return true;

    *revents |= POLLOUT | POLLWRNORM;
    return false;
}

static enum poll_flags unix_poll(struct socket* sock, enum poll_flags events, struct poll_table* table) {
    struct unix_sock* us = unix_of(sock);
    poll_wait(table, &us->read_event);
    poll_wait(table, &us->write_event);

    enum poll_flags revents = 0;
    struct socket* peer = nullptr;

    mutex_lock(&us->lock);
    if (poll_data_locked(sock, us, &revents)) {
        peer = us->peer;
        socket_ref(peer);
    }
    mutex_unlock(&us->lock);

    // Check the peer only after dropping our own lock.
    // We never want to hold both socket locks at once.
    if (peer) {
        if (peer_writable(sock, peer, table && (events & (POLLOUT | POLLWRNORM))))
            revents |= POLLOUT | POLLWRNORM;
        socket_unref(peer);
    }

    return revents;
}

static void unix_close(struct socket* sock) {
    struct unix_sock* us = unix_of(sock);

    mutex_lock(&us->lock);
    // This gets called again from destroy, nothing left to do then.
    if (us->state == UNIX_CLOSED) {
        mutex_unlock(&us->lock);
        return;
    }

    us->state = UNIX_CLOSED;
    struct socket* peer = us->peer;
    us->peer = nullptr;
    struct unix_record* records = tailq_first(&us->records);
    tailq_init(&us->records);
    us->queued = 0;
    struct unix_waiter* waiters = detach_waiters(us);
    mutex_unlock(&us->lock);

    while (records) {
        struct unix_record* next = tailq_next(records, link);
        record_free(records);
        records = next;
    }
    wake_waiters(waiters);
    poll_event_notify(&us->read_event);
    poll_event_notify(&us->write_event);

    if (peer) {
        struct unix_sock* them = unix_of(peer);
        if (connection_oriented(sock)) {
            mutex_lock(&them->lock);
            // Let the peer know we're gone.
            // Its reads return EOF from now on.
            if (them->peer == sock)
                them->peer_closed = true;
            mutex_unlock(&them->lock);
            poll_event_notify(&them->read_event);
            poll_event_notify(&them->write_event);
        }
        socket_unref(peer);
    }
}

static void unix_destroy(struct socket* sock) {
    unix_close(sock);
    mem_free(unix_of(sock), sizeof(struct unix_sock));
}

// TODO: Add bind, listen, accept, connect, disconnect and the SO_PASSCRED and SO_PEERCRED options.
static const struct socket_ops unix_ops = {
    .sendmsg = unix_sendmsg,
    .recvmsg = unix_recvmsg,
    .shutdown = unix_shutdown,
    .getsockname = unix_getsockname,
    .getpeername = unix_getpeername,
    .poll = unix_poll,
    .close = unix_close,
    .destroy = unix_destroy,
};

static struct socket_family unix_family = {
    .name = "unix",
    .family = AF_UNIX,
    .create = unix_create,
    .create_pair = unix_create_pair,
};

static void unix_stage_init(struct boot_info*) {
    errno_t status = socket_register_family(&unix_family);
    assert(status == 0, "Unable to register the unix socket family (%i)", status);
}
INIT_TASK(unix_stage, "net.unix", unix_stage_init);
INIT_DEPENDS(unix_stage, mem_stage);
INIT_ENTAILS(unix_stage, vfs_stage);
