// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <net/net.h>
#include <net/private.h>
#include <string.h>

struct netif* loopback_netif;

static errno_t loopback_send(struct netif* netif, struct netbuf* nb) {
    // Sending on loopback just means receiving the same packet again.
    netif_input(netif, nb);
    return 0;
}

static const struct netif_ops loopback_ops = {
    .send = loopback_send,
};

void loopback_init() {
    struct netif* netif;
    errno_t status = netif_alloc(&loopback_ops, nullptr, nullptr, &netif);
    assert(status == 0, "Unable to allocate the loopback interface (%i)", status);

    memcpy(netif->name, "lo", sizeof("lo"));
    netif->loopback = true;
    atomic_store(&netif->flags, IFF_UP | IFF_RUNNING | IFF_LOOPBACK, ATOMIC_RELAXED);
    netif_register(netif);
    loopback_netif = netif;
}
