// SPDX-License-Identifier: BSD-3-Clause

#include <core/print.h>
#include <fs/ident.h>
#include <net/net.h>
#include <net/private.h>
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
