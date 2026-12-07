// SPDX-License-Identifier: BSD-3-Clause

#include <core/endian.h>
#include <net/net.h>
#include <net/private.h>

static enum packet_type classify(struct netif* netif, const struct mac_addr* dst) {
    if (mac_addr_eq(dst, &MAC_BROADCAST))
        return PACKET_BROADCAST;
    if (mac_addr_is_multicast(dst))
        return PACKET_MULTICAST;
    // Loopback frames don't carry a real MAC and are always for us.
    if (netif->loopback || mac_addr_eq(dst, &netif->mac))
        return PACKET_HOST;
    return PACKET_OTHERHOST;
}

void ether_input(struct netif* netif, struct netbuf* nb) {
    if (nb->len < ETH_HLEN)
        return;

    nb->mac_hdr = nb->data;
    const struct eth_hdr* eth = (const struct eth_hdr*)nb->data;
    const enum packet_type type = classify(netif, &eth->dst);
    // TODO: Let packet sockets see every frame.
    if (type == PACKET_OTHERHOST)
        return;

    nb->protocol = be16_to_cpu(eth->type);
    netbuf_pull(nb, ETH_HLEN);
    // TODO: Hand ARP and IPv4 frames to their protocols.
}

errno_t ether_output(struct netif* netif, const struct mac_addr* dst, struct netbuf* nb) {
    struct eth_hdr* eth = netbuf_push(nb, ETH_HLEN);
    eth->dst = *dst;
    eth->src = netif->mac;
    eth->type = cpu_to_be16(nb->protocol);
    return netif_output(netif, nb);
}
