/*
 * Ring buffer tests: basics, wrap-around, drops, and a many-writer stress run.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ring.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", \
                                          __FILE__, __LINE__, #c); exit(1); } } while (0)

struct test_rec {
    struct psc_rec rec;
    uint32_t writer;
    uint32_t seq;
    uint32_t len;     /* payload bytes after this header */
    uint32_t sum;
    uint8_t payload[];
};

static struct psc_ring_hdr *new_ring(uint32_t cap)
{
    struct psc_ring_hdr *h = calloc(1, psc_ring_total_size(cap));
    CHECK(h);
    psc_ring_init(h, cap, 1, 0, "test");
    CHECK(psc_ring_check(h, psc_ring_total_size(cap)) == 0);
    return h;
}

static int put(struct psc_ring_hdr *h, uint32_t writer, uint32_t seq, uint32_t len)
{
    uint32_t size = PSC_ALIGN8((uint32_t)sizeof(struct test_rec) + len);
    struct test_rec *r = (struct test_rec *)psc_ring_reserve(h, size);
    uint32_t sum = 0;

    if (!r)
        return 0;
    r->writer = writer;
    r->seq = seq;
    r->len = len;
    for (uint32_t i = 0; i < len; i++) {
        r->payload[i] = (uint8_t)(seq + i);
        sum += r->payload[i];
    }
    r->sum = sum;
    psc_ring_commit(&r->rec, size, PSC_REC_OPEN);
    return 1;
}

/* ------------------------------------------------------------ reader side */

#define MAX_WRITERS 8
static uint32_t g_next[MAX_WRITERS];
static uint64_t g_seen;

static void check_cb(const struct psc_rec *rec, uint32_t size, void *ud)
{
    const struct test_rec *r = (const struct test_rec *)rec;
    uint32_t sum = 0;
    (void)ud;

    CHECK(size >= sizeof *r + r->len);
    CHECK(r->writer < MAX_WRITERS);
    /* Records from one writer arrive in order; drops may leave gaps. */
    CHECK(r->seq >= g_next[r->writer]);
    g_next[r->writer] = r->seq + 1;
    for (uint32_t i = 0; i < r->len; i++)
        sum += r->payload[i];
    CHECK(sum == r->sum);
    g_seen++;
}

static void reset_reader(void)
{
    memset(g_next, 0, sizeof g_next);
    g_seen = 0;
}

static void test_basic(void)
{
    struct psc_ring_hdr *h = new_ring(8192);

    reset_reader();
    for (uint32_t i = 0; i < 10; i++)
        CHECK(put(h, 0, i, i * 3));
    CHECK(psc_ring_drain(h, check_cb, NULL, (size_t)-1) == 10);
    CHECK(g_seen == 10);
    CHECK(psc_ring_drain(h, check_cb, NULL, (size_t)-1) == 0);
    CHECK(psc_ring_fill_pct(h) == 0);
    free(h);
}

static void test_wrap_and_drop(void)
{
    struct psc_ring_hdr *h = new_ring(8192);
    uint32_t seq = 0, ok = 0;

    reset_reader();
    /* Fill until full: drops must be counted, never block. */
    while (put(h, 0, seq, 200))
        seq++, ok++;
    CHECK(atomic_load(&h->dropped) == 1);
    CHECK(psc_ring_drain(h, check_cb, NULL, (size_t)-1) == ok);

    /* Many laps with odd sizes exercise PAD records at the end. */
    for (int lap = 0; lap < 2000; lap++) {
        for (int k = 0; k < 7; k++)
            CHECK(put(h, 0, ++seq, (uint32_t)((lap * 37 + k * 11) % 900)));
        psc_ring_drain(h, check_cb, NULL, (size_t)-1);
    }
    CHECK(psc_ring_fill_pct(h) == 0);

    /* Oversized records are refused. */
    CHECK(psc_ring_reserve(h, 8192) == NULL);
    free(h);
}

/* ----------------------------------------------------------- stress test */

struct writer_arg {
    struct psc_ring_hdr *h;
    uint32_t id;
    uint32_t count;
};

static void *writer_main(void *p)
{
    struct writer_arg *a = p;
    for (uint32_t i = 0; i < a->count; i++)
        put(a->h, a->id, i, (i * 13 + a->id) % 300);
    return NULL;
}

static void test_stress(void)
{
    enum { WRITERS = 6, COUNT = 200000 };
    struct psc_ring_hdr *h = new_ring(64 * 1024);
    pthread_t th[WRITERS];
    struct writer_arg args[WRITERS];
    uint64_t dropped, written;

    reset_reader();
    for (uint32_t i = 0; i < WRITERS; i++) {
        args[i] = (struct writer_arg){ h, i, COUNT };
        CHECK(pthread_create(&th[i], NULL, writer_main, &args[i]) == 0);
    }
    for (;;) {
        int alive = 0;
        psc_ring_drain(h, check_cb, NULL, (size_t)-1);
        for (uint32_t i = 0; i < WRITERS; i++)
            if (g_next[i] < COUNT)
                alive = 1;
        if (!alive)
            break;
        /* Exit once writers have finished and the ring is empty. */
        if (atomic_load(&h->written) + atomic_load(&h->dropped) >= (uint64_t)WRITERS * COUNT &&
            atomic_load(&h->read) == atomic_load(&h->reserve))
            break;
    }
    for (uint32_t i = 0; i < WRITERS; i++)
        pthread_join(th[i], NULL);
    psc_ring_drain(h, check_cb, NULL, (size_t)-1);

    dropped = atomic_load(&h->dropped);
    written = atomic_load(&h->written);
    CHECK(written + dropped == (uint64_t)WRITERS * COUNT);
    CHECK(g_seen == written);
    printf("stress: %llu written, %llu dropped\n",
           (unsigned long long)written, (unsigned long long)dropped);
    free(h);
}

int main(void)
{
    test_basic();
    test_wrap_and_drop();
    test_stress();
    puts("test_ring: ok");
    return 0;
}
