// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <core/errno.h>
#include <core/initgraph.h>
#include <core/iovec.h>
#include <core/random.h>
#include <core/tailq.h>
#include <core/utils.h>
#include <core/vec.h>
#include <fs/poll.h>
#include <fs/vfs.h>
#include <mem/alloc.h>
#include <net/socket.h>
#include <proc/process.h>
#include <sync/mutex.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

constexpr size_t SUN_PATH_OFFSET = offsetof(struct __sockaddr_un, sun_path);
constexpr size_t UNIX_STREAM_CHUNK = 0x10000;
constexpr size_t UNIX_MAX_FDS = 253; // From Linux
constexpr size_t UNIX_AUTOBIND_TRIES = 64;
constexpr size_t UNIX_AUTOBIND_DIGITS = 5;

enum unix_state : uint8_t {
    UNIX_IDLE,
    UNIX_CONNECTING,
    UNIX_LISTENING,
    UNIX_CONNECTED,
    UNIX_CLOSED,
};

struct unix_files {
    vec(struct vfs_file*) list;
};

struct unix_addr {
    struct __sockaddr_un sun;
    size_t len;
};

struct unix_record {
    tailq_link(struct unix_record) link;
    size_t len;
    size_t offset;
    struct unix_addr from;
    struct unix_files files;
    bool has_cred;
    struct __ucred cred;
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

    bool bound;
    bool binding;
    struct unix_addr addr;
    struct vfs_node* node;
    bool abstract;
    tailq_link(struct unix_sock) abstract_link;

    struct socket* peer;
    bool peer_closed;
    enum shutdown_flags shutdown;

    tailq_head(struct unix_record) records;
    size_t queued;

    tailq_head(struct unix_sock) backlog;
    tailq_link(struct unix_sock) backlog_link;
    size_t backlog_len;
    size_t backlog_limit;

    struct __ucred cred;
    struct __ucred peer_cred;
    bool has_peer_cred;
    bool passcred;

    struct poll_event read_event;
    struct poll_event write_event;
    tailq_head(struct unix_waiter) waiters;
};

constexpr size_t UNIX_RECORD_OVERHEAD = sizeof(struct unix_record);

static mutex_t abstract_lock;
static tailq_head(struct unix_sock) abstract_names = {nullptr, &abstract_names.tqh_first};

static const struct socket_ops unix_ops;

static struct unix_sock* unix_of(struct socket* sock) {
    return sock->priv;
}

static struct __ucred current_cred() {
    struct process* proc = process_current();
    return (struct __ucred){.pid = proc->pid, .uid = proc->identity.euid, .gid = proc->identity.egid};
}

static bool connection_oriented(struct socket* sock) {
    return sock->type != SOCK_DGRAM;
}

static size_t record_charge(size_t len) {
    return len + UNIX_RECORD_OVERHEAD;
}

static size_t cmsg_align(size_t len) {
    return ROUND_UP(len, sizeof(size_t));
}

static void files_release(struct unix_files* files) {
    vec_foreach(&files->list, i) {
        vfs_file_unref(vec_elem_get(&files->list, i));
    }
    vec_destroy(&files->list);
}

static errno_t files_dup(struct unix_files* dst, const struct unix_files* src) {
    vec_foreach(&src->list, i) {
        struct vfs_file* file = vec_elem_get(&src->list, i);
        errno_t status = vec_push(&dst->list, file);
        if (status)
            return status;
        vfs_file_ref(file);
    }
    return 0;
}

static void record_free(struct unix_record* rec) {
    files_release(&rec->files);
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

static errno_t check_addr(const struct __sockaddr_storage* addr, size_t len) {
    if (len < SUN_PATH_OFFSET || len > sizeof(struct __sockaddr_un))
        return EINVAL;
    if (addr->ss_family != AF_UNIX)
        return EINVAL;
    return 0;
}

static errno_t addr_path(const struct __sockaddr_un* sun, size_t len, char* out) {
    // The path doesn't have to be NUL-terminated.
    // The address length tells us where it ends.
    const size_t n = strnlen(sun->sun_path, len - SUN_PATH_OFFSET);
    if (!n)
        return EINVAL;

    memcpy(out, sun->sun_path, n);
    out[n] = 0;
    return 0;
}

static struct unix_sock* abstract_find(const char* name, size_t len, enum sock_type type) {
    for (struct unix_sock* it = tailq_first(&abstract_names); it; it = tailq_next(it, abstract_link)) {
        if (it->sock->type == type && it->addr.len - SUN_PATH_OFFSET == len &&
            !memcmp(it->addr.sun.sun_path, name, len))
            return it;
    }
    return nullptr;
}

static bool abstract_insert(struct unix_sock* us) {
    const size_t len = us->addr.len - SUN_PATH_OFFSET;

    mutex_lock(&abstract_lock);
    const bool taken = abstract_find(us->addr.sun.sun_path, len, us->sock->type);
    if (!taken) {
        tailq_insert_tail(&abstract_names, us, abstract_link);
        us->abstract = true;
    }
    mutex_unlock(&abstract_lock);

    return !taken;
}

static errno_t resolve_path(struct socket* sock, const struct __sockaddr_un* sun, size_t len, struct socket** out) {
    char path[sizeof(sun->sun_path) + 1];
    errno_t status = addr_path(sun, len, path);
    if (status)
        return status;

    struct process* proc = process_current();
    struct vfs_path root, cwd, found;
    process_root_cwd(proc, &root, &cwd);
    status =
        vfs_path_lookup(root, cwd, path, &proc->identity, VFS_LOOKUP_FOLLOW_SYMLINKS | VFS_LOOKUP_MUST_EXIST, &found);
    vfs_path_drop(root);
    vfs_path_drop(cwd);
    if (status)
        return status;

    struct vfs_node* node = vfs_entry_get_inode(found.entry);
    vfs_path_drop(found);
    if (!node)
        return ECONNREFUSED;

    // Connecting needs write access to the socket file, same as on other systems.
    struct socket* target = nullptr;
    status = vfs_node_try_access(node, &proc->identity, W_OK, false);
    if (status)
        goto out;
    if (node->type != VNODE_SOCKET) {
        status = ECONNREFUSED;
        goto out;
    }

    mutex_lock(&node->lock);
    target = node->socket;
    if (target)
        socket_ref(target);
    mutex_unlock(&node->lock);

    // The file might still be there after its socket closed.
    if (!target)
        status = ECONNREFUSED;

out:
    vfs_node_unref(node);
    *out = target;
    return status;
}

static errno_t resolve_peer(
    struct socket* sock,
    const struct __sockaddr_storage* addr,
    size_t len,
    struct socket** out
) {
    errno_t status = check_addr(addr, len);
    if (status)
        return status;
    // An empty address only makes sense for bind, which then picks a name for us.
    if (len == SUN_PATH_OFFSET)
        return EINVAL;

    const struct __sockaddr_un* sun = (const struct __sockaddr_un*)addr;
    struct socket* target = nullptr;
    // A leading NUL byte means an abstract name.
    // Those live in our own table instead of the filesystem.
    if (sun->sun_path[0] == 0) {
        mutex_lock(&abstract_lock);
        struct unix_sock* found = abstract_find(sun->sun_path, len - SUN_PATH_OFFSET, sock->type);
        if (found) {
            target = found->sock;
            socket_ref(target);
        }
        mutex_unlock(&abstract_lock);

        if (!target)
            return ECONNREFUSED;
    } else {
        status = resolve_path(sock, sun, len, &target);
        if (status)
            return status;
    }

    // A socket can only talk to sockets of its own type.
    if (target->type != sock->type) {
        socket_unref(target);
        return EPROTOTYPE;
    }

    *out = target;
    return 0;
}

static errno_t unix_new(enum sock_type type, int protocol, struct socket** out) {
    struct unix_sock* us = mem_alloc(sizeof(*us), 0);
    if (!us)
        return ENOMEM;

    mutex_init(&us->lock);
    us->state = UNIX_IDLE;
    tailq_init(&us->records);
    tailq_init(&us->backlog);
    tailq_init(&us->waiters);
    poll_event_init(&us->read_event);
    poll_event_init(&us->write_event);
    us->cred = current_cred();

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

    const struct __ucred cred = current_cred();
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
    ua->peer_cred = cred;
    ub->peer_cred = cred;
    ua->has_peer_cred = true;
    ub->has_peer_cred = true;

    *out_a = a;
    *out_b = b;
    return 0;
}

static errno_t bind_path(struct socket* sock, const struct __sockaddr_un* sun, size_t len, struct vfs_node** out) {
    struct unix_sock* us = unix_of(sock);
    char path[sizeof(sun->sun_path) + 1];
    errno_t status = addr_path(sun, len, path);
    if (status)
        return status;

    struct process* proc = process_current();
    struct vfs_path root, cwd;
    process_root_cwd(proc, &root, &cwd);

    mutex_lock(&proc->lock);
    const mode_t umask = proc->umask;
    mutex_unlock(&proc->lock);

    struct vfs_mknod_target target = {.type = VNODE_SOCKET};
    struct vfs_node* node;
    status = vfs_mknod(root, cwd, path, 0777 & ~umask, &target, &proc->identity, &node);
    vfs_path_drop(root);
    vfs_path_drop(cwd);
    // A file that's already there means the address is taken, even if it's an old socket.
    if (status)
        return status == EEXIST ? EADDRINUSE : status;

    // Connecting finds the socket through the inode.
    mutex_lock(&node->lock);
    node->socket = sock;
    mutex_unlock(&node->lock);

    const size_t path_len = strlen(path);
    us->addr.sun.sun_family = AF_UNIX;
    memcpy(us->addr.sun.sun_path, path, path_len + 1);
    us->addr.len = SUN_PATH_OFFSET + path_len + 1;
    *out = node;
    return 0;
}

static errno_t bind_abstract(struct unix_sock* us, const struct __sockaddr_un* sun, size_t len) {
    us->addr.sun.sun_family = AF_UNIX;
    memcpy(us->addr.sun.sun_path, sun->sun_path, len - SUN_PATH_OFFSET);
    us->addr.len = len;
    return abstract_insert(us) ? 0 : EADDRINUSE;
}

static errno_t bind_auto(struct unix_sock* us) {
    // Like on Linux, autobind picks a random five-digit hex name in the abstract namespace.
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < UNIX_AUTOBIND_TRIES; i++) {
        uint32_t value;
        random_fill(&value, sizeof(value));

        us->addr.sun.sun_family = AF_UNIX;
        us->addr.sun.sun_path[0] = 0;
        for (size_t d = 0; d < UNIX_AUTOBIND_DIGITS; d++)
            us->addr.sun.sun_path[UNIX_AUTOBIND_DIGITS - d] = digits[(value >> (d * 4)) & 0xf];
        us->addr.len = SUN_PATH_OFFSET + 1 + UNIX_AUTOBIND_DIGITS;
        if (abstract_insert(us))
            return 0;
    }
    return EADDRINUSE;
}

static errno_t unix_bind(struct socket* sock, const struct __sockaddr_storage* addr, size_t len) {
    struct unix_sock* us = unix_of(sock);
    errno_t status = check_addr(addr, len);
    if (status)
        return status;

    // The actual bind happens without our lock held.
    // The binding flag keeps a second bind from racing with it.
    mutex_lock(&us->lock);
    if (us->bound || us->binding || us->state == UNIX_CLOSED)
        status = EINVAL;
    else
        us->binding = true;
    mutex_unlock(&us->lock);

    if (status)
        return status;

    const struct __sockaddr_un* sun = (const struct __sockaddr_un*)addr;
    struct vfs_node* node = nullptr;
    if (len == SUN_PATH_OFFSET)
        status = bind_auto(us);
    else if (sun->sun_path[0] == 0)
        status = bind_abstract(us, sun, len);
    else
        status = bind_path(sock, sun, len, &node);

    mutex_lock(&us->lock);
    us->binding = false;
    if (!status) {
        us->bound = true;
        us->node = node;
    }
    mutex_unlock(&us->lock);

    return status;
}

static errno_t unix_listen(struct socket* sock, int backlog) {
    struct unix_sock* us = unix_of(sock);
    if (!connection_oriented(sock))
        return EOPNOTSUPP;

    errno_t status = 0;
    mutex_lock(&us->lock);
    if (!us->bound || (us->state != UNIX_IDLE && us->state != UNIX_LISTENING)) {
        status = EINVAL;
    } else {
        us->state = UNIX_LISTENING;
        us->backlog_limit = MIN((size_t)MAX(backlog, 1), (size_t)__SOMAXCONN);
        us->cred = current_cred();
    }
    mutex_unlock(&us->lock);
    return status;
}

static errno_t unix_accept(struct socket* sock, bool nonblock, struct socket** out) {
    struct unix_sock* us = unix_of(sock);
    uint64_t storage;
    const uint64_t* deadline = socket_deadline(sock, false, &storage);

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &us->read_event);

    errno_t status = 0;
    struct unix_sock* conn = nullptr;
    mutex_lock(&us->lock);
    while (true) {
        if (us->state != UNIX_LISTENING) {
            status = EINVAL;
            break;
        }
        conn = tailq_first(&us->backlog);
        if (conn) {
            tailq_remove(&us->backlog, conn, backlog_link);
            us->backlog_len--;
            break;
        }
        if (nonblock) {
            status = EAGAIN;
            break;
        }
        status = socket_wait(&table, &us->lock, deadline);
        if (status)
            break;
    }
    mutex_unlock(&us->lock);
    poll_table_fini(&table);

    if (status)
        return status;
    *out = conn->sock;
    return 0;
}

static errno_t backlog_add(struct unix_sock* listener, struct unix_sock* end, struct __ucred* out_cred) {
    errno_t status = 0;
    mutex_lock(&listener->lock);
    if (listener->state != UNIX_LISTENING || listener->backlog_len >= listener->backlog_limit) {
        status = ECONNREFUSED;
    } else {
        end->bound = true;
        end->addr = listener->addr;
        end->passcred = listener->passcred;
        end->cred = listener->cred;
        *out_cred = listener->cred;
        tailq_insert_tail(&listener->backlog, end, backlog_link);
        listener->backlog_len++;
    }
    mutex_unlock(&listener->lock);
    return status;
}

static errno_t connect_stream(struct socket* sock, struct socket* target) {
    struct unix_sock* us = unix_of(sock);
    struct unix_sock* listener = unix_of(target);

    errno_t status = 0;
    mutex_lock(&us->lock);
    switch (us->state) {
    case UNIX_IDLE:
        us->state = UNIX_CONNECTING;
        break;
    case UNIX_CONNECTING:
        status = EALREADY;
        break;
    case UNIX_CONNECTED:
        status = EISCONN;
        break;
    default:
        status = EINVAL;
        break;
    }
    mutex_unlock(&us->lock);

    if (status)
        return status;

    struct socket* server;
    status = unix_new(sock->type, sock->protocol, &server);
    if (status) {
        mutex_lock(&us->lock);
        us->state = UNIX_IDLE;
        mutex_unlock(&us->lock);
        return status;
    }

    struct unix_sock* end = unix_of(server);
    socket_ref(sock);
    end->peer = sock;
    end->state = UNIX_CONNECTED;
    end->peer_cred = current_cred();
    end->has_peer_cred = true;

    socket_ref(server);
    mutex_lock(&us->lock);
    us->peer = server;
    us->peer_closed = false;
    mutex_unlock(&us->lock);

    struct __ucred listener_cred = {};
    status = backlog_add(listener, end, &listener_cred);

    mutex_lock(&us->lock);
    if (status) {
        us->peer = nullptr;
        us->state = UNIX_IDLE;
    } else {
        us->peer_cred = listener_cred;
        us->has_peer_cred = true;
        us->state = UNIX_CONNECTED;
    }
    mutex_unlock(&us->lock);

    if (status) {
        socket_unref(server);
        socket_release(server);
        return status;
    }

    poll_event_notify(&listener->read_event);
    poll_event_notify(&us->write_event);
    return 0;
}

static errno_t unix_connect(struct socket* sock, const struct __sockaddr_storage* addr, size_t len, bool nonblock) {
    struct unix_sock* us = unix_of(sock);
    struct socket* target;
    errno_t status = resolve_peer(sock, addr, len, &target);
    if (status)
        return status;

    if (connection_oriented(sock)) {
        status = connect_stream(sock, target);
        socket_unref(target);
        return status;
    }

    // Connecting a datagram socket just sets its default destination.
    // It can be changed or cleared again at any time.
    mutex_lock(&us->lock);
    struct socket* old = us->peer;
    us->peer = target;
    mutex_unlock(&us->lock);

    if (old)
        socket_unref(old);
    poll_event_notify(&us->write_event);
    return 0;
}

static errno_t unix_disconnect(struct socket* sock) {
    struct unix_sock* us = unix_of(sock);
    if (connection_oriented(sock))
        return EOPNOTSUPP;

    mutex_lock(&us->lock);
    struct socket* old = us->peer;
    us->peer = nullptr;
    mutex_unlock(&us->lock);

    if (old)
        socket_unref(old);
    return 0;
}

static errno_t parse_rights(const void* control, size_t len, struct unix_files* files) {
    const size_t header = cmsg_align(sizeof(struct __cmsghdr));
    struct process* proc = process_current();
    const uint8_t* buf = control;
    size_t off = 0;
    while (off < len && len - off >= sizeof(struct __cmsghdr)) {
        struct __cmsghdr hdr;
        memcpy(&hdr, buf + off, sizeof(hdr));
        if (hdr.cmsg_len < sizeof(hdr) || hdr.cmsg_len > len - off)
            return EINVAL;

        if (hdr.cmsg_level == __SOL_SOCKET && hdr.cmsg_type == __SCM_RIGHTS) {
            const size_t count = hdr.cmsg_len > header ? (hdr.cmsg_len - header) / sizeof(int) : 0;
            for (size_t i = 0; i < count; i++) {
                if (vec_length(&files->list) >= UNIX_MAX_FDS)
                    return EINVAL;
                int fd;
                memcpy(&fd, buf + off + header + i * sizeof(int), sizeof(fd));
                struct vfs_file* file = process_fd_get(proc, fd);
                if (!file)
                    return EBADF;
                errno_t status = vec_push(&files->list, file);
                if (status) {
                    vfs_file_unref(file);
                    return status;
                }
            }
        }
        off += cmsg_align(hdr.cmsg_len);
    }
    return 0;
}

static bool put_cmsg(struct socket_msg* msg, size_t* off, int type, const void* data, size_t len) {
    const size_t header = cmsg_align(sizeof(struct __cmsghdr));
    const size_t total = header + len;
    if (*off > msg->control_len || msg->control_len - *off < total)
        return false;

    uint8_t* buf = (uint8_t*)msg->control + *off;
    const struct __cmsghdr hdr = {.cmsg_len = total, .cmsg_level = __SOL_SOCKET, .cmsg_type = type};
    memset(buf, 0, header);
    memcpy(buf, &hdr, sizeof(hdr));
    memcpy(buf + header, data, len);

    const size_t space = MIN(cmsg_align(total), msg->control_len - *off);
    memset(buf + total, 0, space - total);
    *off += space;
    return true;
}

static void deliver_control(struct socket_msg* msg, const struct __ucred* cred, struct unix_files* files) {
    const size_t count = vec_length(&files->list);
    if (!msg->control || !msg->control_len) {
        if (cred || count)
            msg->out_flags |= MSG_CTRUNC;
        msg->control_len = 0;
        // There's nowhere to put the fds and they just get closed.
        files_release(files);
        return;
    }

    size_t off = 0;
    if (cred && !put_cmsg(msg, &off, __SCM_CREDENTIALS, cred, sizeof(*cred)))
        msg->out_flags |= MSG_CTRUNC;

    if (count) {
        // We only install as many fds as fit into what's left of the control buffer.
        const size_t header = cmsg_align(sizeof(struct __cmsghdr));
        const size_t room = msg->control_len - off > header ? (msg->control_len - off - header) / sizeof(int) : 0;
        const size_t want = MIN(count, room);
        int* fds = want ? mem_alloc(want * sizeof(int), 0) : nullptr;

        size_t installed = 0;
        if (fds) {
            struct process* proc = process_current();
            const bool cloexec = msg->flags & MSG_CMSG_CLOEXEC;
            while (installed < want &&
                   !process_fd_alloc(proc, vec_elem_get(&files->list, installed), cloexec, &fds[installed]))
                installed++;
        }

        if (installed < count)
            msg->out_flags |= MSG_CTRUNC;
        if (installed)
            put_cmsg(msg, &off, __SCM_RIGHTS, fds, installed * sizeof(int));
        mem_free(fds, want * sizeof(int));
    }

    files_release(files);
    msg->control_len = off;
}

static void set_name(struct socket_msg* msg, const struct unix_addr* from) {
    if (!msg->name)
        return;
    memcpy(msg->name, &from->sun, MIN(from->len, sizeof(*msg->name)));
    msg->name_len = from->len;
}

static errno_t get_target(struct socket* sock, struct socket_msg* msg, struct socket** out, struct unix_addr* from) {
    struct unix_sock* us = unix_of(sock);
    const bool named = msg->name && msg->name_len;

    errno_t status = 0;
    struct socket* target = nullptr;

    mutex_lock(&us->lock);
    // The receiver gets our bound address as the sender.
    // Unbound sockets stay anonymous.
    if (us->bound)
        *from = us->addr;
    else
        from->len = 0;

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
    } else if (!named) {
        target = us->peer;
        if (!target)
            status = ENOTCONN;
    }
    if (target)
        socket_ref(target);
    mutex_unlock(&us->lock);

    if (!status && !target)
        status = resolve_peer(sock, msg->name, msg->name_len, &target);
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

static errno_t enqueue(
    struct unix_sock* them,
    struct socket_msg* msg,
    size_t len,
    struct unix_files* files,
    const struct __ucred* cred,
    const struct unix_addr* from
) {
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
    rec->from = *from;
    rec->files = *files;
    vec_init(&files->list);
    rec->has_cred = cred;
    if (cred)
        rec->cred = *cred;

    tailq_insert_tail(&them->records, rec, link);
    // Count the record header too, or lots of tiny records would never fill up the buffer.
    them->queued += record_charge(len);
    poll_event_notify(&them->read_event);
    return 0;
}

static errno_t send_stream(
    struct socket* sock,
    struct socket* target,
    struct socket_msg* msg,
    struct unix_files* files,
    const struct unix_addr* from,
    size_t* out_sent
) {
    struct unix_sock* us = unix_of(sock);
    struct unix_sock* them = unix_of(target);
    const size_t total = iovec_iter_len(msg->iter);
    const bool nonblock = msg->flags & MSG_DONTWAIT;
    const struct __ucred sender = current_cred();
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
                status = enqueue(them, msg, chunk, files, them->passcred ? &sender : nullptr, from);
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

static errno_t send_record(
    struct socket* sock,
    struct socket* target,
    struct socket_msg* msg,
    struct unix_files* files,
    const struct unix_addr* from,
    size_t* out_sent
) {
    struct unix_sock* us = unix_of(sock);
    struct unix_sock* them = unix_of(target);
    const size_t len = iovec_iter_len(msg->iter);
    const bool nonblock = msg->flags & MSG_DONTWAIT;
    const struct __ucred sender = current_cred();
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
                status = enqueue(them, msg, len, files, them->passcred ? &sender : nullptr, from);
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

    struct unix_files files = {};
    errno_t status = msg->control_len ? parse_rights(msg->control, msg->control_len, &files) : 0;

    struct socket* target = nullptr;
    struct unix_addr from;
    if (!status)
        status = get_target(sock, msg, &target, &from);
    if (!status) {
        if (sock->type == SOCK_STREAM)
            status = send_stream(sock, target, msg, &files, &from, out_sent);
        else
            status = send_record(sock, target, msg, &files, &from, out_sent);
    }

    if (target)
        socket_unref(target);
    // The fds are still here if the send failed before a record took them.
    files_release(&files);
    if (status == EPIPE)
        socket_send_sigpipe(msg->flags);
    return status;
}

static bool cred_matches(const struct unix_record* rec, bool has_cred, const struct __ucred* cred) {
    if (rec->has_cred != has_cred)
        return false;
    return !has_cred || !memcmp(&rec->cred, cred, sizeof(*cred));
}

struct recv_meta {
    struct unix_files files;
    struct __ucred cred;
    bool has_cred;
    struct unix_addr from;
};

static errno_t take_meta(struct unix_record* rec, bool peek, struct recv_meta* meta) {
    meta->has_cred = rec->has_cred;
    meta->cred = rec->cred;
    meta->from = rec->from;
    if (peek)
        return files_dup(&meta->files, &rec->files);

    meta->files = rec->files;
    vec_init(&rec->files.list);
    return 0;
}

static errno_t finish_recv(struct socket_msg* msg, struct recv_meta* meta, errno_t status) {
    if (status) {
        files_release(&meta->files);
        return status;
    }

    set_name(msg, &meta->from);
    deliver_control(msg, meta->has_cred ? &meta->cred : nullptr, &meta->files);
    return 0;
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

    struct recv_meta meta = {};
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

        // Stop at records whose fds or credentials differ from what we already returned.
        bool stop_after = false;
        if (copied) {
            if (!vec_is_empty(&rec->files.list) || !cred_matches(rec, meta.has_cred, &meta.cred))
                break;
        } else {
            status = take_meta(rec, peek, &meta);
            if (status)
                break;
            stop_after = !vec_is_empty(&meta.files.list);
        }

        size_t done = 0;
        status = iovec_iter_copy_to(msg->iter, rec->data + off, MIN(rec->len - off, want - copied), &done);
        if (status && !copied && !done && !peek) {
            rec->files = meta.files;
            vec_init(&meta.files.list);
            break;
        }

        copied += done;
        consume_stream_locked(us, &rec, &off, done, peek);
        if (status) {
            status = 0;
            break;
        }
        if (stop_after)
            break;
    }

    // There's room in the queue again, wake up anyone who's waiting to send.
    if (!peek && copied)
        waiters = detach_waiters(us);
    mutex_unlock(&us->lock);

    poll_table_fini(&table);
    wake_waiters(waiters);

    status = finish_recv(msg, &meta, status);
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

    struct recv_meta meta = {};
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
            status = take_meta(rec, peek, &meta);
        }
        if (!status && !peek) {
            tailq_remove(&us->records, rec, link);
            us->queued -= record_charge(len);
            record_free(rec);
            waiters = detach_waiters(us);
        }
    }
    mutex_unlock(&us->lock);

    poll_table_fini(&table);
    wake_waiters(waiters);

    status = finish_recv(msg, &meta, status);
    // With MSG_TRUNC the caller wants to know how long the record really was.
    if (!status)
        *out_received = (msg->flags & MSG_TRUNC) ? len : copied;
    return status;
}

static errno_t unix_recvmsg(struct socket* sock, struct socket_msg* msg, size_t* out_received) {
    *out_received = 0;
    if (msg->flags & MSG_OOB)
        return EOPNOTSUPP;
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
    struct unix_sock* us = unix_of(sock);

    mutex_lock(&us->lock);
    if (us->bound) {
        memcpy(out, &us->addr.sun, us->addr.len);
        *out_len = us->addr.len;
    } else {
        out->ss_family = AF_UNIX;
        *out_len = sizeof(__sa_family_t);
    }
    mutex_unlock(&us->lock);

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

static errno_t unix_getsockopt(struct socket* sock, int level, int name, void* buf, size_t* len) {
    struct unix_sock* us = unix_of(sock);
    if (level != __SOL_SOCKET)
        return ENOPROTOOPT;

    errno_t status = 0;
    mutex_lock(&us->lock);
    switch (name) {
    case __SO_ACCEPTCONN:
        socket_put_int(buf, len, us->state == UNIX_LISTENING);
        break;
    case __SO_PASSCRED:
        socket_put_int(buf, len, us->passcred);
        break;
    case __SO_PEERCRED:
        if (us->has_peer_cred)
            socket_put_option(buf, len, &us->peer_cred, sizeof(us->peer_cred));
        else
            status = ENOTCONN;
        break;
    default:
        status = ENOPROTOOPT;
        break;
    }
    mutex_unlock(&us->lock);
    return status;
}

static errno_t unix_setsockopt(struct socket* sock, int level, int name, const void* buf, size_t len) {
    struct unix_sock* us = unix_of(sock);
    if (level != __SOL_SOCKET || name != __SO_PASSCRED)
        return ENOPROTOOPT;

    int value;
    if (len < sizeof(value))
        return EINVAL;
    memcpy(&value, buf, sizeof(value));

    mutex_lock(&us->lock);
    us->passcred = value != 0;
    mutex_unlock(&us->lock);
    return 0;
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
    if (us->state == UNIX_LISTENING) {
        if (!tailq_empty(&us->backlog))
            revents |= POLLIN | POLLRDNORM;
    } else if (poll_data_locked(sock, us, &revents)) {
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
    struct vfs_node* node = us->node;
    us->node = nullptr;
    const bool abstract = us->abstract;
    us->abstract = false;
    struct unix_sock* pending = tailq_first(&us->backlog);
    tailq_init(&us->backlog);
    us->backlog_len = 0;
    struct unix_record* records = tailq_first(&us->records);
    tailq_init(&us->records);
    us->queued = 0;
    struct unix_waiter* waiters = detach_waiters(us);
    mutex_unlock(&us->lock);

    // The socket file stays around after close, like on other systems.
    // It just doesn't lead anywhere anymore.
    if (node) {
        mutex_lock(&node->lock);
        if (node->socket == sock)
            node->socket = nullptr;
        mutex_unlock(&node->lock);
        vfs_node_unref(node);
    }
    if (abstract) {
        mutex_lock(&abstract_lock);
        tailq_remove(&abstract_names, us, abstract_link);
        mutex_unlock(&abstract_lock);
    }

    while (pending) {
        struct unix_sock* next = tailq_next(pending, backlog_link);
        socket_release(pending->sock);
        pending = next;
    }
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

static const struct socket_ops unix_ops = {
    .bind = unix_bind,
    .listen = unix_listen,
    .accept = unix_accept,
    .connect = unix_connect,
    .disconnect = unix_disconnect,
    .sendmsg = unix_sendmsg,
    .recvmsg = unix_recvmsg,
    .shutdown = unix_shutdown,
    .getsockname = unix_getsockname,
    .getpeername = unix_getpeername,
    .getsockopt = unix_getsockopt,
    .setsockopt = unix_setsockopt,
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
