// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "net: " fmt

#include <core/assert.h>
#include <core/init.h>
#include <core/initgraph.h>
#include <core/print.h>
#include <net/net.h>
#include <net/private.h>
#include <string.h>

struct netif* loopback_netif;

constexpr uint8_t LOOPBACK_PREFIXLEN = 8;

static errno_t loopback_send(struct netif* netif, struct netbuf* nb) {
    // Sending on loopback just means receiving the same packet again.
    netif_input(netif, nb);
    return 0;
}

static const struct netif_ops loopback_ops = {
    .send = loopback_send,
};

[[__init]]
static void loopback_stage_init(struct boot_info*) {
    struct netif* netif;
    errno_t status = netif_alloc(&loopback_ops, nullptr, nullptr, &netif);
    assert(status == 0, "Unable to allocate the loopback interface (%i)", status);

    memcpy(netif->name, "lo", sizeof("lo"));
    netif->loopback = true;
    atomic_store(&netif->flags, IFF_UP | IFF_RUNNING | IFF_LOOPBACK, ATOMIC_RELAXED);
    netif_register(netif);
    loopback_netif = netif;

    const struct inet_addr addr = inet_addr_from_v4(IPV4_ADDR(127, 0, 0, 1));
    status = netif_addr_add(netif, &addr, LOOPBACK_PREFIXLEN);
    assert(status == 0, "Unable to assign the loopback address (%i)", status);

    char addr_str[INET_ADDR_STRLEN];
    inet_addr_format(&addr, addr_str);
    log("Bringing up lo %s/%u\n", addr_str, LOOPBACK_PREFIXLEN);
}

INIT_TASK(loopback_stage, "net.loopback", loopback_stage_init);
INIT_DEPENDS(loopback_stage, net_stage);
