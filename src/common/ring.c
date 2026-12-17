/*
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#include "ring.h"

#include <string.h>

static inline uint8_t *ring_data(struct psc_ring_hdr *h)
{
    return (uint8_t *)h + h->data_offset;
}

size_t psc_ring_total_size(uint32_t capacity)
{
    return (size_t)PSC_RING_DATA_OFFSET + capacity;
}

void psc_ring_init(struct psc_ring_hdr *h, uint32_t capacity,
                   int32_t pid, int32_t ppid, const char *name)
{
    h->version = PSC_LAYOUT_VERSION;
    h->pid = pid;
    h->ppid = ppid;
    h->capacity = capacity & ~7u;
    h->data_offset = PSC_RING_DATA_OFFSET;
    if (name) {
        size_t n = strlen(name);
        if (n >= PSC_NAME_MAX)
            n = PSC_NAME_MAX - 1;
        memcpy(h->name, name, n);
        h->name[n] = '\0';
    }
    atomic_store_explicit(&h->reserve, 0, memory_order_relaxed);
    atomic_store_explicit(&h->read, 0, memory_order_relaxed);
    atomic_store_explicit(&h->dropped, 0, memory_order_relaxed);
    atomic_store_explicit(&h->written, 0, memory_order_relaxed);
    /* The magic is written last: a reader that sees it sees a whole header. */
    atomic_thread_fence(memory_order_release);
    h->magic = PSC_RING_MAGIC;
}

int psc_ring_check(const struct psc_ring_hdr *h, size_t mapped_size)
{
    if (h->magic != PSC_RING_MAGIC || h->version != PSC_LAYOUT_VERSION)
        return -1;
    if (h->data_offset != PSC_RING_DATA_OFFSET || (h->capacity & 7u) != 0)
        return -1;
    if (h->capacity < PSC_RING_MIN_KB * 1024u ||
        h->capacity > PSC_RING_MAX_KB * 1024u)
        return -1;
    if (mapped_size < psc_ring_total_size(h->capacity))
        return -1;
    return 0;
}

struct psc_rec *psc_ring_reserve(struct psc_ring_hdr *h, uint32_t size)
{
    const uint32_t cap = h->capacity;
    uint64_t r = atomic_load_explicit(&h->reserve, memory_order_relaxed);
    uint32_t pad;

    if (size < sizeof(struct psc_rec) || (size & 7u) || size > cap / 2) {
        atomic_fetch_add_explicit(&h->dropped, 1, memory_order_relaxed);
        return NULL;
    }

    for (;;) {
        uint64_t rd = atomic_load_explicit(&h->read, memory_order_acquire);
        uint32_t pos = (uint32_t)(r % cap);
        uint64_t need = size;

        pad = 0;
        if (pos + size > cap) {
            pad = cap - pos;
            need += pad;
        }
        if (r + need - rd > cap) {
            atomic_fetch_add_explicit(&h->dropped, 1, memory_order_relaxed);
            return NULL;
        }
        if (atomic_compare_exchange_weak_explicit(&h->reserve, &r, r + need,
                                                  memory_order_acq_rel,
                                                  memory_order_relaxed))
            break;
    }

    if (pad) {
        struct psc_rec *p = (struct psc_rec *)(ring_data(h) + (r % cap));
        psc_ring_commit(p, pad, PSC_REC_PAD);
        r += pad;
    }
    atomic_fetch_add_explicit(&h->written, 1, memory_order_relaxed);
    return (struct psc_rec *)(ring_data(h) + (r % cap));
}

void psc_ring_commit(struct psc_rec *rec, uint32_t size, uint16_t type)
{
    rec->type = type;
    rec->reserved = 0;
    atomic_store_explicit(&rec->size_commit, size | PSC_REC_COMMIT,
                          memory_order_release);
}

size_t psc_ring_drain(struct psc_ring_hdr *h, psc_ring_cb cb, void *ud, size_t max)
{
    const uint32_t cap = h->capacity;
    uint64_t rd = atomic_load_explicit(&h->read, memory_order_relaxed);
    uint64_t wr = atomic_load_explicit(&h->reserve, memory_order_acquire);
    size_t n = 0;

    while (rd < wr && n < max) {
        struct psc_rec *rec = (struct psc_rec *)(ring_data(h) + (rd % cap));
        uint32_t sc = atomic_load_explicit(&rec->size_commit, memory_order_acquire);
        uint32_t size = sc & PSC_REC_SIZE_MASK;

        if (!(sc & PSC_REC_COMMIT))
            break;
        if (size < sizeof(struct psc_rec) || (size & 7u) ||
            (rd % cap) + size > cap) {
            /* Corrupt record: skip to the writers' position. */
            memset(ring_data(h), 0, cap);
            atomic_store_explicit(&h->read, wr, memory_order_release);
            return n;
        }
        if (rec->type != PSC_REC_PAD) {
            cb(rec, size, ud);
            n++;
        }
        memset(rec, 0, size);
        rd += size;
        atomic_store_explicit(&h->read, rd, memory_order_release);
    }
    return n;
}

unsigned psc_ring_fill_pct(const struct psc_ring_hdr *h)
{
    uint64_t rd = atomic_load_explicit(&((struct psc_ring_hdr *)h)->read,
                                       memory_order_relaxed);
    uint64_t wr = atomic_load_explicit(&((struct psc_ring_hdr *)h)->reserve,
                                       memory_order_relaxed);
    if (h->capacity == 0 || wr <= rd)
        return 0;
    return (unsigned)((wr - rd) * 100u / h->capacity);
}
