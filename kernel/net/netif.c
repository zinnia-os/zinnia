// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "net: " fmt

#include <core/assert.h>
#include <core/print.h>
#include <core/utils.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>
#include <mem/usercopy.h>
#include <net/net.h>
#include <net/private.h>
#include <net/socket.h>
#include <proc/sched.h>
#include <stdcountof.h>
#include <string.h>
#include <zinnia/sockios.h>

constexpr size_t NETIF_RX_LIMIT = 512;
constexpr uint8_t NETIF_DEFAULT_PREFIX = 24;

struct workqueue* net_wq;

static struct rwlock netifs_lock;
static tailq_head(struct netif) netifs = {nullptr, &netifs.tqh_first};
static uint32_t next_index = 1;
static uint32_t next_eth;
static struct sys_node* net_sys;

static void netif_sys_add(struct netif* netif);

static void stat_add(struct netif* netif, enum netif_stat stat, uint64_t value) {
    atomic_fetch_add(&netif->stats[stat], value, ATOMIC_RELAXED);
}

void netif_ref(struct netif* netif) {
    refcount_inc(&netif->rc);
}

void netif_unref(struct netif* netif) {
    if (!refcount_dec(&netif->rc))
        return;

    struct netif_addr* addr;
    while ((addr = tailq_first(&netif->addrs))) {
        tailq_remove(&netif->addrs, addr, link);
        mem_free(addr, sizeof(*addr));
    }
    mem_free(netif, sizeof(*netif));
}

static void netif_rx_work(struct work* work) {
    struct netif* netif = containerof(work, struct netif, rx_work);
    while (true) {
        spin_lock(&netif->rx_lock);
        struct netbuf* nb = tailq_first(&netif->rx_queue);
        if (nb) {
            tailq_remove(&netif->rx_queue, nb, link);
            netif->rx_queued--;
        }
        spin_unlock(&netif->rx_lock);
        if (!nb)
            break;

        ether_input(netif, nb);
        netbuf_unref(nb);
    }
}

errno_t netif_alloc(const struct netif_ops* ops, void* priv, const struct mac_addr* mac, struct netif** out) {
    struct netif* netif = mem_alloc(sizeof(*netif), 0);
    if (!netif)
        return ENOMEM;

    refcount_init(&netif->rc);
    netif->ops = ops;
    netif->priv = priv;
    netif->mac = mac ? *mac : MAC_ZERO;
    netif->mtu = ETH_DATA_LEN;
    atomic_init(&netif->flags, IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST);
    rwlock_init(&netif->addr_lock);
    tailq_init(&netif->addrs);
    spin_init(&netif->rx_lock);
    tailq_init(&netif->rx_queue);
    work_init(&netif->rx_work, netif_rx_work);

    *out = netif;
    return 0;
}

errno_t netif_register(struct netif* netif) {
    rwlock_write_lock(&netifs_lock);
    netif->index = next_index++;
    if (!netif->name[0])
        ksnprintf(netif->name, sizeof(netif->name), "eth%u", next_eth++);
    netif_ref(netif);
    tailq_insert_tail(&netifs, netif, link);
    netif_sys_add(netif);
    rwlock_write_unlock(&netifs_lock);

    char mac[MAC_ADDR_STRLEN];
    mac_addr_format(&netif->mac, mac);
    log("Registered interface %s (%s)\n", netif->name, mac);
    return 0;
}

void netif_input(struct netif* netif, struct netbuf* nb) {
    // The packet keeps the interface alive until the stack is done with it.
    netif_ref(netif);
    if (nb->netif)
        netif_unref(nb->netif);
    nb->netif = netif;

    spin_lock(&netif->rx_lock);
    // If the stack can't keep up, drop packets here instead of queueing up memory forever.
    const bool full = netif->rx_queued >= NETIF_RX_LIMIT;
    if (!full) {
        tailq_insert_tail(&netif->rx_queue, nb, link);
        netif->rx_queued++;
    }
    spin_unlock(&netif->rx_lock);

    if (full) {
        stat_add(netif, NETIF_RX_DROPPED, 1);
        netbuf_unref(nb);
        return;
    }
    stat_add(netif, NETIF_RX_BYTES, nb->len);
    stat_add(netif, NETIF_RX_PACKETS, 1);
    work_queue(net_wq, &netif->rx_work);
}

errno_t netif_output(struct netif* netif, struct netbuf* nb) {
    if (nb->len > ETH_FRAME_LEN || nb->len < ETH_HLEN) {
        stat_add(netif, NETIF_TX_ERRORS, 1);
        netbuf_unref(nb);
        return EMSGSIZE;
    }
    // TODO: Show outgoing traffic to packet sockets.
    const size_t len = nb->len;
    errno_t status = netif->ops->send(netif, nb);
    if (status) {
        stat_add(netif, NETIF_TX_ERRORS, 1);
    } else {
        stat_add(netif, NETIF_TX_BYTES, len);
        stat_add(netif, NETIF_TX_PACKETS, 1);
    }
    return status;
}

static struct netif* find_netif(bool (*match)(struct netif* netif, const void* ctx), const void* ctx) {
    rwlock_read_lock(&netifs_lock);
    struct netif* netif = tailq_first(&netifs);
    while (netif && !match(netif, ctx))
        netif = tailq_next(netif, link);

    // Take the reference under the lock to keep the interface from going away.
    if (netif)
        netif_ref(netif);
    rwlock_read_unlock(&netifs_lock);

    return netif;
}

struct name_query {
    const char* name;
    size_t len;
};

static bool match_name(struct netif* netif, const void* ctx) {
    const struct name_query* q = ctx;
    return strnlen(netif->name, IFNAMSIZ) == q->len && !memcmp(netif->name, q->name, q->len);
}

struct netif* netif_by_name(const char* name, size_t len) {
    // Names from userspace aren't always terminated.
    const struct name_query q = {.name = name, .len = strnlen(name, MIN(len, IFNAMSIZ))};
    return find_netif(match_name, &q);
}

static bool match_index(struct netif* netif, const void* ctx) {
    return netif->index == *(const uint32_t*)ctx;
}

struct netif* netif_by_index(uint32_t index) {
    return find_netif(match_index, &index);
}

static bool match_default(struct netif* netif, const void* ctx) {
    return !netif->loopback;
}

struct netif* netif_default() {
    return find_netif(match_default, nullptr);
}

static struct netif_addr* addr_find(struct netif* netif, const struct inet_addr* addr) {
    for (struct netif_addr* it = tailq_first(&netif->addrs); it; it = tailq_next(it, link)) {
        if (inet_addr_eq(&it->addr, addr))
            return it;
    }
    return nullptr;
}

errno_t netif_addr_add(struct netif* netif, const struct inet_addr* addr, uint8_t prefixlen) {
    struct netif_addr* entry = mem_alloc(sizeof(*entry), 0);
    if (!entry)
        return ENOMEM;

    entry->addr = *addr;
    entry->prefixlen = prefixlen;

    rwlock_write_lock(&netif->addr_lock);
    const bool exists = addr_find(netif, addr);
    if (!exists)
        tailq_insert_tail(&netif->addrs, entry, link);
    rwlock_write_unlock(&netif->addr_lock);

    if (exists) {
        mem_free(entry, sizeof(*entry));
        return EEXIST;
    }

    // Add a route to the address's own subnet because everything on it is reachable directly.
    const struct inet_addr net = inet_addr_mask(addr, prefixlen);
    const struct inet_addr on_link = {.family = AF_UNSPEC};
    errno_t status = route_add(&net, prefixlen, &on_link, netif);

    // Keep the address if another address on this interface already routes that subnet.
    if (status && status != EEXIST) {
        netif_addr_del(netif, addr);
        return status;
    }

    return 0;
}

errno_t netif_addr_del(struct netif* netif, const struct inet_addr* addr) {
    rwlock_write_lock(&netif->addr_lock);
    struct netif_addr* entry = addr_find(netif, addr);
    if (entry)
        tailq_remove(&netif->addrs, entry, link);
    rwlock_write_unlock(&netif->addr_lock);

    if (!entry)
        return EADDRNOTAVAIL;

    // Ignore the result because the subnet route may belong to another address and be gone already.
    const struct inet_addr net = inet_addr_mask(&entry->addr, entry->prefixlen);
    route_del(&net, entry->prefixlen, netif);

    mem_free(entry, sizeof(*entry));

    return 0;
}

bool netif_addr_first(struct netif* netif, enum address_family family, struct netif_addr* out) {
    rwlock_read_lock(&netif->addr_lock);
    struct netif_addr* it = tailq_first(&netif->addrs);
    while (it && it->addr.family != family)
        it = tailq_next(it, link);
    if (it)
        *out = *it;
    rwlock_read_unlock(&netif->addr_lock);

    return it;
}

static void put_sockaddr_in(struct __sockaddr* out, uint32_t addr_be) {
    // Copy through a typed struct because `out` is only a generic sockaddr.
    struct __sockaddr_in sin = {.sin_family = AF_INET, .sin_addr.s_addr = addr_be};
    memcpy(out, &sin, sizeof(sin));
}

static errno_t get_sockaddr_in(const struct __sockaddr* in, struct ipv4_addr* out) {
    struct __sockaddr_in sin;
    memcpy(&sin, in, sizeof(sin));
    if (sin.sin_family != AF_INET)
        return EAFNOSUPPORT;

    out->be = sin.sin_addr.s_addr;
    return 0;
}

static errno_t mask_to_prefix(uint32_t mask, uint8_t* out) {
    uint8_t prefixlen = 0;
    while (prefixlen < IPV4_ADDR_BITS && (mask & (1U << (IPV4_ADDR_BITS - 1 - prefixlen))))
        prefixlen++;

    // A mask with a hole in it has no prefix length.
    if (ipv4_prefix_mask(prefixlen) != mask)
        return EINVAL;

    *out = prefixlen;
    return 0;
}

static errno_t ioctl_ifconf(__user struct __ifconf* uconf) {
    struct __ifconf conf;
    if (!usercopy_read(&conf, uconf, sizeof(conf)))
        return EFAULT;

    if (conf.ifc_len < 0)
        return EINVAL;

    // If no buffer is provided, userspace just wants to know the size of the buffer.
    const size_t max = conf.ifc_buf ? conf.ifc_len / sizeof(struct __ifreq) : SIZE_MAX;
    size_t count = 0;
    errno_t status = 0;

    rwlock_read_lock(&netifs_lock);
    for (struct netif* netif = tailq_first(&netifs); netif && count < max; netif = tailq_next(netif, link)) {
        // Count every interface but only write entries when there's a buffer.
        if (conf.ifc_buf) {
            struct __ifreq req = {};
            memcpy(req.ifr_name, netif->name, IFNAMSIZ);

            // Interfaces without an IPv4 address report 0.
            struct netif_addr addr;
            put_sockaddr_in(&req.ifr_addr, netif_addr_first(netif, AF_INET, &addr) ? addr.addr.v4.be : 0);

            __user struct __ifreq* dst = (__user struct __ifreq*)(conf.ifc_buf + count * sizeof(req));
            if (!usercopy_write(dst, &req, sizeof(req))) {
                status = EFAULT;
                break;
            }
        }

        count++;
    }
    rwlock_read_unlock(&netifs_lock);

    if (status)
        return status;

    conf.ifc_len = count * sizeof(struct __ifreq);

    return usercopy_write(uconf, &conf, sizeof(conf)) ? 0 : EFAULT;
}

static errno_t ifreq_get(struct netif* netif, uintptr_t request, struct __ifreq* req) {
    switch (request) {
    case SIOCGIFINDEX:
        req->ifr_ifindex = netif->index;
        return 0;
    case SIOCGIFHWADDR:
        memset(&req->ifr_hwaddr, 0, sizeof(req->ifr_hwaddr));
        req->ifr_hwaddr.sa_family = __ARPHRD_ETHER;
        memcpy(req->ifr_hwaddr.sa_data, netif->mac.bytes, ETH_ALEN);
        return 0;
    case SIOCGIFADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR: {
        struct netif_addr addr;
        if (!netif_addr_first(netif, AF_INET, &addr))
            return EADDRNOTAVAIL;

        const uint32_t mask = ipv4_prefix_mask(addr.prefixlen);
        if (request == SIOCGIFADDR)
            put_sockaddr_in(&req->ifr_addr, addr.addr.v4.be);
        else if (request == SIOCGIFNETMASK)
            put_sockaddr_in(&req->ifr_netmask, cpu_to_be32(mask));
        else
            put_sockaddr_in(&req->ifr_broadaddr, addr.addr.v4.be | cpu_to_be32(~mask));
        return 0;
    }
    case SIOCGIFFLAGS:
        req->ifr_flags = atomic_load(&netif->flags, ATOMIC_RELAXED);
        return 0;
    case SIOCGIFMTU:
        req->ifr_mtu = netif->mtu;
        return 0;
    default:
        return ENOTTY;
    }
}

static errno_t set_v4_addr(struct netif* netif, struct ipv4_addr ip) {
    struct netif_addr old;
    const bool had = netif_addr_first(netif, AF_INET, &old);
    // Keep the old prefix because the old ioctls set address and netmask separately.
    const uint8_t prefixlen = had ? old.prefixlen : NETIF_DEFAULT_PREFIX;
    if (had)
        netif_addr_del(netif, &old.addr);

    const struct inet_addr addr = inet_addr_from_v4(ip);
    char buf[INET_ADDR_STRLEN];
    inet_addr_format(&addr, buf);
    log("%s address %s\n", netif->name, buf);

    // Setting 0.0.0.0 only removes the address.
    if (!ip.be)
        return 0;

    return netif_addr_add(netif, &addr, prefixlen);
}

static errno_t set_v4_prefix(struct netif* netif, uint8_t prefixlen) {
    struct netif_addr old;
    if (!netif_addr_first(netif, AF_INET, &old))
        return EADDRNOTAVAIL;

    log("%s prefix length %u\n", netif->name, prefixlen);
    netif_addr_del(netif, &old.addr);

    return netif_addr_add(netif, &old.addr, prefixlen);
}

static errno_t ifreq_set(struct netif* netif, uintptr_t request, const struct __ifreq* req) {
    switch (request) {
    case SIOCSIFMTU:
    case SIOCSIFBRDADDR:
        // TODO
        return 0;
    case SIOCSIFADDR: {
        struct ipv4_addr ip;
        errno_t status = get_sockaddr_in(&req->ifr_addr, &ip);
        if (status)
            return status;

        return set_v4_addr(netif, ip);
    }
    case SIOCSIFNETMASK: {
        struct ipv4_addr mask;
        errno_t status = get_sockaddr_in(&req->ifr_netmask, &mask);
        if (status)
            return status;

        uint8_t prefixlen;
        status = mask_to_prefix(be32_to_cpu(mask.be), &prefixlen);
        if (status)
            return status;

        return set_v4_prefix(netif, prefixlen);
    }
    case SIOCSIFFLAGS:
        log("%s flags %#06x\n", netif->name, (uint16_t)req->ifr_flags);
        atomic_store(&netif->flags, req->ifr_flags, ATOMIC_RELAXED);
        return 0;
    default:
        return ENOTTY;
    }
}

static bool ifreq_is_set(uintptr_t request) {
    switch (request) {
    case SIOCSIFMTU:
    case SIOCSIFBRDADDR:
    case SIOCSIFADDR:
    case SIOCSIFNETMASK:
    case SIOCSIFFLAGS:
        return true;
    default:
        return false;
    }
}

static errno_t ioctl_ifreq(uintptr_t request, __user struct __ifreq* ureq) {
    struct __ifreq req;
    if (!usercopy_read(&req, ureq, sizeof(req)))
        return EFAULT;

    struct netif* netif = netif_by_name(req.ifr_name, IFNAMSIZ);
    if (!netif)
        return ENODEV;

    const bool set = ifreq_is_set(request);
    errno_t status = set ? ifreq_set(netif, request, &req) : ifreq_get(netif, request, &req);
    netif_unref(netif);

    if (status)
        return status;

    // Only the get requests have something to hand back.
    if (!set && !usercopy_write(ureq, &req, sizeof(req)))
        return EFAULT;

    return 0;
}

static errno_t ioctl_ifname(__user struct __ifreq* ureq) {
    struct __ifreq req;
    if (!usercopy_read(&req, ureq, sizeof(req)))
        return EFAULT;

    // This is the only request that names the interface by index.
    struct netif* netif = netif_by_index(req.ifr_ifindex);
    if (!netif)
        return ENODEV;

    memcpy(req.ifr_name, netif->name, IFNAMSIZ);
    netif_unref(netif);

    return usercopy_write(ureq, &req, sizeof(req)) ? 0 : EFAULT;
}

static errno_t rtentry_parse_dst(const struct __rtentry* rt, struct inet_addr* out_dst, uint8_t* out_prefixlen) {
    struct ipv4_addr dst;
    errno_t status = get_sockaddr_in(&rt->rt_dst, &dst);
    if (status)
        return status;

    // Start with a host route because that's what a missing mask means.
    uint8_t prefixlen = IPV4_ADDR_BITS;
    if (!(rt->rt_flags & RTF_HOST)) {
        struct ipv4_addr mask;
        if (get_sockaddr_in(&rt->rt_genmask, &mask) == 0) {
            status = mask_to_prefix(be32_to_cpu(mask.be), &prefixlen);
            if (status)
                return status;
        } else if (!dst.be) {
            // 0.0.0.0 without a mask is the default route.
            prefixlen = 0;
        }
    }

    const struct inet_addr addr = inet_addr_from_v4(dst);
    *out_dst = inet_addr_mask(&addr, prefixlen);
    *out_prefixlen = prefixlen;

    return 0;
}

static errno_t rtentry_get_dev(const struct __rtentry* rt, struct netif** out) {
    const __user char* uname = (const __user char*)rt->rt_dev;
    *out = nullptr;

    // The device is optional.
    if (!uname)
        return 0;

    size_t len;
    if (!usercopy_strlen(uname, IFNAMSIZ, &len))
        return EFAULT;

    char name[IFNAMSIZ] = {};
    if (!usercopy_read(name, uname, MIN(len, IFNAMSIZ - 1)))
        return EFAULT;

    *out = netif_by_name(name, IFNAMSIZ);
    if (!*out)
        return ENODEV;

    return 0;
}

static errno_t ioctl_route(uintptr_t request, __user struct __rtentry* urt) {
    struct __rtentry rt;
    if (!usercopy_read(&rt, urt, sizeof(rt)))
        return EFAULT;

    struct inet_addr dst;
    uint8_t prefixlen;
    errno_t status = rtentry_parse_dst(&rt, &dst, &prefixlen);
    if (status)
        return status;

    struct inet_addr gateway = {.family = AF_UNSPEC};
    if (rt.rt_flags & RTF_GATEWAY) {
        struct ipv4_addr gw;
        status = get_sockaddr_in(&rt.rt_gateway, &gw);
        if (status)
            return status;

        gateway = inet_addr_from_v4(gw);
    }

    struct netif* netif;
    status = rtentry_get_dev(&rt, &netif);
    if (status)
        return status;

    char dst_buf[INET_ADDR_STRLEN];
    inet_addr_format(&dst, dst_buf);

    if (request == SIOCDELRT) {
        status = route_del(&dst, prefixlen, netif);
        log("Dropped route %s/%u\n", dst_buf, prefixlen);
        goto out;
    }

    // Use whatever interface can reach the gateway if no device was given.
    if (!netif && gateway.family == AF_INET) {
        struct inet_addr next_hop;
        route_lookup(&gateway, nullptr, &netif, &next_hop);
    }

    if (!netif)
        netif = netif_default();
    if (!netif)
        return ENETUNREACH;

    status = route_add(&dst, prefixlen, &gateway, netif);

    char gw_buf[INET_ADDR_STRLEN];
    inet_addr_format(&gateway, gw_buf);
    log("%s route %s/%u via %s\n", netif->name, dst_buf, prefixlen, gw_buf);

out:
    if (netif)
        netif_unref(netif);

    return status;
}

static bool ioctl_is_route(uintptr_t request) {
    return request == SIOCADDRT || request == SIOCDELRT;
}

errno_t netif_ioctl(uintptr_t request, uintptr_t arg) {
    // Only root may change an interface or the route table.
    if ((ifreq_is_set(request) || ioctl_is_route(request)) && !net_privileged())
        return EPERM;

    switch (request) {
    case SIOCGIFCONF:
        return ioctl_ifconf((__user struct __ifconf*)arg);
    case SIOCGIFNAME:
        return ioctl_ifname((__user struct __ifreq*)arg);
    case SIOCADDRT:
    case SIOCDELRT:
        return ioctl_route(request, (__user struct __rtentry*)arg);
    case SIOCGIFINDEX:
    case SIOCGIFHWADDR:
    case SIOCGIFADDR:
    case SIOCGIFNETMASK:
    case SIOCGIFBRDADDR:
    case SIOCGIFFLAGS:
    case SIOCGIFMTU:
    case SIOCSIFMTU:
    case SIOCSIFBRDADDR:
    case SIOCSIFADDR:
    case SIOCSIFNETMASK:
    case SIOCSIFFLAGS:
        return ioctl_ifreq(request, (__user struct __ifreq*)arg);
    default:
        return ENOTTY;
    }
}

static void net_stage_init(struct boot_info* info) {
    errno_t status = workqueue_create("knet", SCHED_PRIO_WORK_HIGH, &net_wq);
    assert(status == 0, "Unable to create the network workqueue (%i)", status);
}

INIT_TASK(net_stage, "net", net_stage_init);
INIT_DEPENDS(net_stage, mem_stage, workqueue_stage);

static errno_t netif_stat_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    const struct netif* netif = sys_node_priv(attr);
    return sys_put_u64(buf, atomic_load(&netif->stats[sys_node_arg(attr)], ATOMIC_RELAXED));
}

static errno_t netif_mtu_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u32(buf, ((const struct netif*)sys_node_priv(attr))->mtu);
}

static errno_t netif_index_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u32(buf, ((const struct netif*)sys_node_priv(attr))->index);
}

static errno_t netif_flags_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u32(buf, atomic_load(&((struct netif*)sys_node_priv(attr))->flags, ATOMIC_RELAXED));
}

static errno_t netif_mac_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    memcpy(buf, ((const struct netif*)sys_node_priv(attr))->mac.bytes + index, count);
    return 0;
}

static const struct sys_attr netif_attrs[] = {
    SYS_ATTR("rx_bytes", uint64_t, 0444, netif_stat_get, NETIF_RX_BYTES),
    SYS_ATTR("rx_packets", uint64_t, 0444, netif_stat_get, NETIF_RX_PACKETS),
    SYS_ATTR("rx_dropped", uint64_t, 0444, netif_stat_get, NETIF_RX_DROPPED),
    SYS_ATTR("tx_bytes", uint64_t, 0444, netif_stat_get, NETIF_TX_BYTES),
    SYS_ATTR("tx_packets", uint64_t, 0444, netif_stat_get, NETIF_TX_PACKETS),
    SYS_ATTR("tx_errors", uint64_t, 0444, netif_stat_get, NETIF_TX_ERRORS),
    SYS_ATTR("mtu", uint32_t, 0444, netif_mtu_get),
    SYS_ATTR("index", uint32_t, 0444, netif_index_get),
    SYS_ATTR("flags", uint32_t, 0444, netif_flags_get),
    SYS_ATTR_ARRAY("mac", uint8_t, sizeof(struct mac_addr), 0444, netif_mac_get),
};

static void netif_sys_release(void* priv) {
    netif_unref(priv);
}

static void netif_sys_add(struct netif* netif) {
    if (!net_sys)
        return;
    errno_t status = sys_dir_create(net_sys, netif->name, 0555, netif, &netif->sys);
    if (!status) {
        netif_ref(netif);
        sys_node_set_release(netif->sys, netif_sys_release);
        status = sys_attrs_create(netif->sys, netif_attrs, countof(netif_attrs), netif);
    }
    if (status)
        log_warn("Unable to create /sys/net/%s (%i)\n", netif->name, status);
}

[[__init]]
static void net_sysfs_init(struct boot_info*) {
    rwlock_write_lock(&netifs_lock);
    errno_t status = sys_subsystem_create("net", &net_sys);
    if (status)
        log_warn("Unable to create /sys/net (%i)\n", status);
    // Interfaces that showed up before sysfs was ready still need their directories.
    for (struct netif* netif = tailq_first(&netifs); !status && netif; netif = tailq_next(netif, link))
        netif_sys_add(netif);
    rwlock_write_unlock(&netifs_lock);
}
INIT_TASK(net_sysfs_stage, "net.sysfs", net_sysfs_init);
INIT_DEPENDS(net_sysfs_stage, sysfs_stage, net_stage);
