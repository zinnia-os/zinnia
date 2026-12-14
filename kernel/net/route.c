// SPDX-License-Identifier: BSD-3-Clause

#include <mem/alloc.h>
#include <net/net.h>
#include <sync/rwlock.h>

static struct rwlock routes_lock;
static tailq_head(struct route) routes = {nullptr, &routes.tqh_first};

static bool route_matches(const struct route* r, const struct inet_addr* dst, uint8_t prefixlen, struct netif* netif) {
    return r->prefixlen == prefixlen && inet_addr_eq(&r->dst, dst) && (!netif || r->netif == netif);
}

errno_t route_add(
    const struct inet_addr* dst,
    uint8_t prefixlen,
    const struct inet_addr* gateway,
    struct netif* netif
) {
    struct route* route = mem_alloc(sizeof(*route), 0);
    if (!route)
        return ENOMEM;

    route->dst = *dst;
    route->prefixlen = prefixlen;
    route->gateway = *gateway;
    route->netif = netif;

    rwlock_write_lock(&routes_lock);
    struct route* it = tailq_first(&routes);
    while (it && !(route_matches(it, dst, prefixlen, netif) && inet_addr_eq(&it->gateway, gateway)))
        it = tailq_next(it, link);
    // Take a reference because the route keeps its interface alive until it's deleted.
    if (!it) {
        netif_ref(netif);
        tailq_insert_tail(&routes, route, link);
    }
    rwlock_write_unlock(&routes_lock);

    if (it) {
        mem_free(route, sizeof(*route));
        return EEXIST;
    }

    return 0;
}

errno_t route_del(const struct inet_addr* dst, uint8_t prefixlen, struct netif* netif) {
    rwlock_write_lock(&routes_lock);
    struct route* it = tailq_first(&routes);
    while (it && !route_matches(it, dst, prefixlen, netif))
        it = tailq_next(it, link);
    if (it)
        tailq_remove(&routes, it, link);
    rwlock_write_unlock(&routes_lock);

    if (!it)
        return ESRCH;

    netif_unref(it->netif);
    mem_free(it, sizeof(*it));

    return 0;
}

errno_t route_lookup(
    const struct inet_addr* dst,
    struct netif* only,
    struct netif** out_netif,
    struct inet_addr* out_next_hop
) {
    errno_t status = ENETUNREACH;

    rwlock_read_lock(&routes_lock);
    struct route* best = nullptr;
    for (struct route* it = tailq_first(&routes); it; it = tailq_next(it, link)) {
        if (only && it->netif != only)
            continue;
        // Skip routes that are no more specific than the best one so far.
        if (best && it->prefixlen <= best->prefixlen)
            continue;
        if (inet_addr_prefix_match(dst, &it->dst, it->prefixlen))
            best = it;
    }
    if (best) {
        netif_ref(best->netif);
        *out_netif = best->netif;
        *out_next_hop = best->gateway.family == AF_UNSPEC ? *dst : best->gateway;
        status = 0;
    }
    rwlock_read_unlock(&routes_lock);

    return status;
}
