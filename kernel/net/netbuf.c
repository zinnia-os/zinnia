// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <mem/alloc.h>
#include <net/net.h>
#include <stdckdint.h>

errno_t netbuf_alloc(size_t headroom, size_t len, struct netbuf** out) {
    size_t size;
    if (ckd_add(&size, headroom, len))
        return EMSGSIZE;

    struct netbuf* nb = mem_alloc(sizeof(*nb) + size, ALLOC_NOZERO);
    if (!nb)
        return ENOMEM;

    refcount_init(&nb->rc);
    nb->netif = nullptr;
    nb->protocol = 0;
    nb->size = size;
    // Lower layers prepend their headers into the headroom without copying.
    nb->data = nb->buf + headroom;
    nb->len = len;
    nb->mac_hdr = nullptr;
    nb->net_hdr = nullptr;
    *out = nb;
    return 0;
}

void netbuf_ref(struct netbuf* nb) {
    refcount_inc(&nb->rc);
}

void netbuf_unref(struct netbuf* nb) {
    if (!refcount_dec(&nb->rc))
        return;
    if (nb->netif)
        netif_unref(nb->netif);
    mem_free(nb, sizeof(*nb) + nb->size);
}

size_t netbuf_headroom(const struct netbuf* nb) {
    return nb->data - nb->buf;
}

void* netbuf_push(struct netbuf* nb, size_t len) {
    assert(netbuf_headroom(nb) >= len, "netbuf: Not enough headroom (%zu < %zu)", netbuf_headroom(nb), len);
    nb->data -= len;
    nb->len += len;
    return nb->data;
}

void* netbuf_pull(struct netbuf* nb, size_t len) {
    if (nb->len < len)
        return nullptr;
    void* old = nb->data;
    nb->data += len;
    nb->len -= len;
    return old;
}

void netbuf_trim(struct netbuf* nb, size_t len) {
    if (len < nb->len)
        nb->len = len;
}
