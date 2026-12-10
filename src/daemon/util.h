/*
 * Small helpers for periscoped: growable buffer, string table, JSON.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef PERISCOPED_UTIL_H
#define PERISCOPED_UTIL_H

#include <stddef.h>
#include <stdint.h>

/* ----------------------------------------------------------- byte buffer */

struct buf {
    uint8_t *data;
    size_t len;
    size_t cap;
};

int  buf_reserve(struct buf *b, size_t extra);
int  buf_append(struct buf *b, const void *p, size_t n);
int  buf_printf(struct buf *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
void buf_consume(struct buf *b, size_t n);   /* drop n bytes from the front */
void buf_free(struct buf *b);

/* Append a JSON string literal (with quotes), escaping as needed. */
int  buf_json_str(struct buf *b, const char *s);

/* ----------------------------------------------------------- string table */

/*
 * Interns strings and gives each a stable id starting at 1. `sent` tracks how
 * many ids the current client has already received.
 */
struct strtab {
    char    **strs;     /* strs[id], index 0 unused */
    uint16_t *lens;
    uint32_t  count;    /* highest id handed out */
    uint32_t  cap;
    uint32_t *slots;    /* open-addressing hash of ids */
    uint32_t  nslots;
    uint32_t  sent;
};

void     strtab_init(struct strtab *t);
uint32_t strtab_intern(struct strtab *t, const char *s, size_t len); /* 0 on OOM */
void     strtab_free(struct strtab *t);

/*
 * Append a PWP STRINGS frame for ids (from, to] to `out`. Returns 0 when
 * there was nothing to send or the frame was written, -1 on OOM.
 */
int strtab_frame(const struct strtab *t, uint32_t from, uint32_t to, struct buf *out);

/* ------------------------------------------------------------------ JSON */

/*
 * Minimal lookups in a flat JSON object, enough for PWP commands. They
 * return 0 on success, -1 when the key is missing or has the wrong type.
 */
int json_get_str(const char *json, const char *key, char *out, size_t outsz);
int json_get_int(const char *json, const char *key, long long *out);
int json_get_bool(const char *json, const char *key, int *out);

/* ----------------------------------------------------------------- clock */

/*
 * Converts the lens's raw timestamps (ClockCycles() on QNX, CLOCK_MONOTONIC
 * nanoseconds elsewhere) to wall-clock nanoseconds, from one pair of
 * readings taken together.
 */
struct clockconv {
    uint64_t raw0;        /* raw clock at the anchor */
    int64_t  wall0_ns;    /* wall clock at the anchor, ns since the epoch */
    uint64_t per_sec;     /* raw ticks per second */
};

/* Wall-clock ns for a raw timestamp; earlier timestamps are fine too. */
int64_t clockconv_wall(const struct clockconv *c, uint64_t raw);

/* ----------------------------------------------------------------- errno */

/* Symbolic name of an errno value ("EACCES"), or NULL when unknown. */
const char *errno_name(int err);

#endif /* PERISCOPED_UTIL_H */
