// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/atomic.h>
#include <core/endian.h>
#include <core/errno.h>
#include <core/initgraph.h>
#include <core/refcount.h>
#include <core/tailq.h>
#include <core/workqueue.h>
#include <net/socket.h>
#include <sync/rwlock.h>
#include <sync/spin.h>
#include <stddef.h>
#include <stdint.h>
#include <zinnia/net.h>

constexpr size_t IFNAMSIZ = __IFNAMSIZ;
constexpr size_t ETH_ALEN = 6;
constexpr size_t ETH_HLEN = 14;
constexpr size_t ETH_DATA_LEN = 1500;
constexpr size_t ETH_FRAME_LEN = ETH_HLEN + ETH_DATA_LEN;
constexpr size_t NET_HEADROOM = 64;
constexpr size_t INET_ADDR_STRLEN = 46;
constexpr uint8_t IPV4_ADDR_BITS = 32;
constexpr size_t MAC_ADDR_STRLEN = 18;

enum eth_protocol : uint16_t {
    ETH_P_ALL = __ETH_P_ALL,
    ETH_P_IP = __ETH_P_IP,
    ETH_P_ARP = __ETH_P_ARP,
    ETH_P_IPV6 = __ETH_P_IPV6,
};

enum packet_type : uint8_t {
    PACKET_HOST = __PACKET_HOST,
    PACKET_BROADCAST = __PACKET_BROADCAST,
    PACKET_MULTICAST = __PACKET_MULTICAST,
    PACKET_OTHERHOST = __PACKET_OTHERHOST,
    PACKET_OUTGOING = __PACKET_OUTGOING,
};

enum route_flags : uint16_t {
    RTF_UP = __RTF_UP,
    RTF_GATEWAY = __RTF_GATEWAY,
    RTF_HOST = __RTF_HOST,
};

enum netif_flags : uint16_t {
    IFF_UP = __IFF_UP,
    IFF_BROADCAST = __IFF_BROADCAST,
    IFF_LOOPBACK = __IFF_LOOPBACK,
    IFF_RUNNING = __IFF_RUNNING,
    IFF_MULTICAST = __IFF_MULTICAST,
};

struct mac_addr {
    uint8_t bytes[ETH_ALEN];
};

struct ipv4_addr {
    uint32_t be;
};

struct ipv6_addr {
    uint8_t bytes[16];
};

struct inet_addr {
    enum address_family family;
    union {
        struct ipv4_addr v4;
        struct ipv6_addr v6;
    };
};

static constexpr struct mac_addr MAC_ZERO = {};
static constexpr struct mac_addr MAC_BROADCAST = {{0xff, 0xff, 0xff, 0xff, 0xff, 0xff}};

bool mac_addr_eq(const struct mac_addr* a, const struct mac_addr* b);
bool mac_addr_is_multicast(const struct mac_addr* addr);
void mac_addr_format(const struct mac_addr* addr, char buf[static MAC_ADDR_STRLEN]);

#define IPV4_ADDR(a, b, c, d) \
    ((struct ipv4_addr){.be = cpu_to_be32(((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (d))})

// Returns the host order IPv4 netmask for a prefix of `prefixlen` bits.
static inline uint32_t ipv4_prefix_mask(uint8_t prefixlen) {
    return prefixlen ? UINT32_MAX << (32 - prefixlen) : 0;
}

struct inet_addr inet_addr_from_v4(struct ipv4_addr addr);
bool inet_addr_eq(const struct inet_addr* a, const struct inet_addr* b);
// Returns whether the first `prefixlen` bits of `a` and `b` are the same.
bool inet_addr_prefix_match(const struct inet_addr* a, const struct inet_addr* b, uint8_t prefixlen);
// Returns `addr` with everything after the first `prefixlen` bits cleared.
struct inet_addr inet_addr_mask(const struct inet_addr* addr, uint8_t prefixlen);
void inet_addr_format(const struct inet_addr* addr, char buf[static INET_ADDR_STRLEN]);

struct netif;

struct netbuf {
    struct refcount rc;
    struct netif* netif;
    enum eth_protocol protocol;
    uint8_t* data;
    size_t len;
    uint8_t* mac_hdr;
    uint8_t* net_hdr;
    size_t size;
    tailq_link(struct netbuf) link;
    uint8_t buf[];
};

errno_t netbuf_alloc(size_t headroom, size_t len, struct netbuf** out);
void netbuf_ref(struct netbuf* nb);
void netbuf_unref(struct netbuf* nb);
size_t netbuf_headroom(const struct netbuf* nb);
void* netbuf_push(struct netbuf* nb, size_t len);
void* netbuf_pull(struct netbuf* nb, size_t len);
void netbuf_trim(struct netbuf* nb, size_t len);

struct netif_ops {
    errno_t (*send)(struct netif* netif, struct netbuf* nb);
};

struct netif_addr {
    struct inet_addr addr;
    uint8_t prefixlen;
    tailq_link(struct netif_addr) link;
};

enum netif_stat : uint8_t {
    NETIF_RX_BYTES,
    NETIF_RX_PACKETS,
    NETIF_RX_DROPPED,
    NETIF_TX_BYTES,
    NETIF_TX_PACKETS,
    NETIF_TX_ERRORS,
    NETIF_STAT_COUNT,
};

struct sys_node;

struct netif {
    struct refcount rc;
    const struct netif_ops* ops;
    void* priv;
    struct mac_addr mac;
    char name[IFNAMSIZ];
    uint32_t index;
    uint32_t mtu;
    _Atomic(uint16_t) flags;
    bool loopback;

    struct rwlock addr_lock;
    tailq_head(struct netif_addr) addrs;

    struct spinlock rx_lock;
    tailq_head(struct netbuf) rx_queue;
    size_t rx_queued;
    struct work rx_work;

    _Atomic(uint64_t) stats[NETIF_STAT_COUNT];
    struct sys_node* sys;

    tailq_link(struct netif) link;
};

errno_t netif_alloc(const struct netif_ops* ops, void* priv, const struct mac_addr* mac, struct netif** out);
errno_t netif_register(struct netif* netif);
void netif_input(struct netif* netif, struct netbuf* nb);
errno_t netif_output(struct netif* netif, struct netbuf* nb);

void netif_ref(struct netif* netif);
void netif_unref(struct netif* netif);

// Returns a new reference to the interface with this name, or null.
struct netif* netif_by_name(const char* name, size_t len);
// Returns a new reference to the interface with this index, or null.
struct netif* netif_by_index(uint32_t index);
// Returns a new reference to the first interface that isn't the loopback, or null.
struct netif* netif_default();

// Adds `addr` with a prefix of `prefixlen` bits to `netif`.
errno_t netif_addr_add(struct netif* netif, const struct inet_addr* addr, uint8_t prefixlen);
// Removes `addr` from `netif`.
errno_t netif_addr_del(struct netif* netif, const struct inet_addr* addr);
// Copies the first address of `family` on `netif` into `out` and returns whether there is one.
bool netif_addr_first(struct netif* netif, enum address_family family, struct netif_addr* out);

// Handles the interface ioctls that work on any socket.
errno_t netif_ioctl(uintptr_t request, uintptr_t arg);

struct route {
    struct inet_addr dst;
    uint8_t prefixlen;
    struct inet_addr gateway;
    struct netif* netif;
    tailq_link(struct route) link;
};

// Adds a route that sends packets for `dst`/`prefixlen` out of `netif`, through `gateway` if it has one.
errno_t route_add(const struct inet_addr* dst, uint8_t prefixlen, const struct inet_addr* gateway, struct netif* netif);
// Removes the route to `dst`/`prefixlen`. If `netif` is null, it does it on every netif device.
errno_t route_del(const struct inet_addr* dst, uint8_t prefixlen, struct netif* netif);
// Returns a new reference to the interface that reaches `dst` and the next hop, using only `only` if set.
errno_t route_lookup(
    const struct inet_addr* dst,
    struct netif* only,
    struct netif** out_netif,
    struct inet_addr* out_next_hop
);

INIT_EXTERN(net_stage);
