/*
 * Lock-free many-writer, one-reader ring buffer in shared memory.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef PERISCOPE_RING_H
#define PERISCOPE_RING_H

#include <stddef.h>
#include <stdint.h>
#include "periscope/layout.h"

/* Bytes to map for a ring whose data area holds `capacity` bytes. */
size_t psc_ring_total_size(uint32_t capacity);

/* Initialise a zero-filled mapping. `name` may be NULL. */
void psc_ring_init(struct psc_ring_hdr *h, uint32_t capacity,
                   int32_t pid, int32_t ppid, const char *name);

/* Basic sanity check of a mapped ring; returns 0 when usable. */
int psc_ring_check(const struct psc_ring_hdr *h, size_t mapped_size);

/*
 * Reserve `size` bytes (a multiple of 8, header included). Returns the record
 * start, or NULL when the ring is full (the drop counter is incremented).
 * Async-signal-safe and lock-free.
 */
struct psc_rec *psc_ring_reserve(struct psc_ring_hdr *h, uint32_t size);

/* Publish a reserved record. */
void psc_ring_commit(struct psc_rec *rec, uint32_t size, uint16_t type);

typedef void (*psc_ring_cb)(const struct psc_rec *rec, uint32_t size, void *ud);

/*
 * Consume committed records in order, calling `cb` for each non-PAD record,
 * stopping at the first uncommitted one or after `max` records. Single reader
 * only. Returns the number of records passed to `cb`.
 */
size_t psc_ring_drain(struct psc_ring_hdr *h, psc_ring_cb cb, void *ud, size_t max);

/* Percentage of the data area currently in use. */
unsigned psc_ring_fill_pct(const struct psc_ring_hdr *h);

#endif /* PERISCOPE_RING_H */
