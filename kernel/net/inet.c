// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <core/init.h>
#include <core/initgraph.h>
#include <core/print.h>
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
