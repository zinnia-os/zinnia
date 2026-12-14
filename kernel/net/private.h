// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <net/net.h>
#include <stddef.h>
#include <stdint.h>

struct [[__packed]] eth_hdr {
    struct mac_addr dst;
    struct mac_addr src;
    uint16_t type;
};

static_assert(sizeof(struct eth_hdr) == ETH_HLEN);

extern struct workqueue* net_wq;
extern struct netif* loopback_netif;

// Returns whether the current process may change the network configuration.
bool net_privileged();

void ether_input(struct netif* netif, struct netbuf* nb);
errno_t ether_output(struct netif* netif, const struct mac_addr* dst, struct netbuf* nb);
