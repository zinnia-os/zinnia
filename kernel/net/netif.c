// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "net: " fmt

#include <core/assert.h>
#include <core/print.h>
#include <core/utils.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>
#include <net/net.h>
#include <net/private.h>
#include <proc/sched.h>
#include <stdcountof.h>
#include <string.h>

constexpr size_t NETIF_RX_LIMIT = 512;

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

static void net_stage_init(struct boot_info* info) {
    errno_t status = workqueue_create("knet", SCHED_PRIO_WORK_HIGH, &net_wq);
    assert(status == 0, "Unable to create the network workqueue (%i)", status);

    loopback_init();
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
