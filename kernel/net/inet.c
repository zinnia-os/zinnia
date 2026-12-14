// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <core/endian.h>
#include <core/init.h>
#include <core/initgraph.h>
#include <core/print.h>
#include <core/utils.h>
#include <fs/ident.h>
#include <net/net.h>
#include <net/private.h>
#include <net/socket.h>
#include <proc/process.h>
#include <string.h>

bool mac_addr_eq(const struct mac_addr* a, const struct mac_addr* b) {
    return !memcmp(a->bytes, b->bytes, ETH_ALEN);
}

bool mac_addr_is_multicast(const struct mac_addr* addr) {
    return addr->bytes[0] & 1;
}

struct inet_addr inet_addr_from_v4(struct ipv4_addr addr) {
    return (struct inet_addr){.family = AF_INET, .v4 = addr};
}

bool inet_addr_eq(const struct inet_addr* a, const struct inet_addr* b) {
    if (a->family != b->family)
        return false;

    switch (a->family) {
    case AF_INET:
        return a->v4.be == b->v4.be;
    case AF_INET6:
        return !memcmp(a->v6.bytes, b->v6.bytes, sizeof(a->v6.bytes));
    default:
        return true;
    }
}

struct inet_addr inet_addr_mask(const struct inet_addr* addr, uint8_t prefixlen) {
    struct inet_addr out = *addr;

    switch (addr->family) {
    case AF_INET:
        out.v4.be &= cpu_to_be32(ipv4_prefix_mask(MIN(prefixlen, IPV4_ADDR_BITS)));
        break;
    case AF_INET6:
        for (size_t i = 0; i < sizeof(out.v6.bytes); i++) {
            const size_t bits = i * 8;
            if (prefixlen <= bits)
                out.v6.bytes[i] = 0;
            else if (prefixlen < bits + 8)
                out.v6.bytes[i] &= 0xff << (8 - (prefixlen - bits));
        }
        break;
    default:
        break;
    }

    return out;
}

bool inet_addr_prefix_match(const struct inet_addr* a, const struct inet_addr* b, uint8_t prefixlen) {
    if (a->family != b->family)
        return false;

    const struct inet_addr ma = inet_addr_mask(a, prefixlen);
    const struct inet_addr mb = inet_addr_mask(b, prefixlen);

    return inet_addr_eq(&ma, &mb);
}

void inet_addr_format(const struct inet_addr* addr, char buf[static INET_ADDR_STRLEN]) {
    switch (addr->family) {
    case AF_INET: {
        const uint32_t v = be32_to_cpu(addr->v4.be);
        ksnprintf(buf, INET_ADDR_STRLEN, "%u.%u.%u.%u", v >> 24, (v >> 16) & 0xff, (v >> 8) & 0xff, v & 0xff);
        break;
    }
    case AF_INET6: {
        const uint8_t* b = addr->v6.bytes;
        size_t off = 0;
        for (size_t i = 0; i < 16; i += 2)
            off += ksnprintf(buf + off, INET_ADDR_STRLEN - off, i ? ":%x" : "%x", (b[i] << 8) | b[i + 1]);
        break;
    }
    default:
        ksnprintf(buf, INET_ADDR_STRLEN, "none");
        break;
    }
}

void mac_addr_format(const struct mac_addr* addr, char buf[static MAC_ADDR_STRLEN]) {
    const uint8_t* m = addr->bytes;
    ksnprintf(buf, MAC_ADDR_STRLEN, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

bool net_privileged() {
    return ident_is_root(&process_current()->identity, false);
}

// TODO: Replace this with real UDP sockets.
static const struct socket_ops inet_stub_ops = {};

static errno_t inet_create(enum sock_type type, int protocol, struct socket** out) {
    // TODO: Add SOCK_STREAM and SOCK_RAW.
    if (type != SOCK_DGRAM)
        return ESOCKTNOSUPPORT;

    return socket_alloc(AF_INET, type, protocol, &inet_stub_ops, nullptr, out);
}

static struct socket_family inet_family = {
    .name = "inet",
    .family = AF_INET,
    .create = inet_create,
};

[[__init]]
static void inet_stage_init(struct boot_info*) {
    errno_t status = socket_register_family(&inet_family);
    assert(status == 0, "Unable to register the inet socket family (%i)", status);
}

INIT_TASK(inet_stage, "net.inet", inet_stage_init);
INIT_DEPENDS(inet_stage, mem_stage);
INIT_ENTAILS(inet_stage, vfs_stage);
