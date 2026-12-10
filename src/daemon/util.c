/*
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pwp/pwp.h"

/* ----------------------------------------------------------- byte buffer */

int buf_reserve(struct buf *b, size_t extra)
{
    size_t need = b->len + extra;
    if (need <= b->cap)
        return 0;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < need)
        cap *= 2;
    uint8_t *p = realloc(b->data, cap);
    if (!p)
        return -1;
    b->data = p;
    b->cap = cap;
    return 0;
}

int buf_append(struct buf *b, const void *p, size_t n)
{
    if (n == 0)
        return 0;
    if (buf_reserve(b, n) != 0)
        return -1;
    memcpy(b->data + b->len, p, n);
    b->len += n;
    return 0;
}

int buf_printf(struct buf *b, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0 || buf_reserve(b, (size_t)n + 1) != 0)
        return -1;
    va_start(ap, fmt);
    vsnprintf((char *)b->data + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
    return 0;
}

void buf_consume(struct buf *b, size_t n)
{
    if (n >= b->len) {
        b->len = 0;
        return;
    }
    memmove(b->data, b->data + n, b->len - n);
    b->len -= n;
}

void buf_free(struct buf *b)
{
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

int buf_json_str(struct buf *b, const char *s)
{
    if (buf_append(b, "\"", 1) != 0)
        return -1;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        int rc;
        if (c == '"' || c == '\\')
            rc = buf_printf(b, "\\%c", c);
        else if (c < 0x20)
            rc = buf_printf(b, "\\u%04x", c);
        else
            rc = buf_append(b, s, 1);
        if (rc != 0)
            return -1;
    }
    return buf_append(b, "\"", 1);
}

/* ----------------------------------------------------------- string table */

static uint32_t fnv1a(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint8_t)s[i];
        h *= 16777619u;
    }
    return h;
}

void strtab_init(struct strtab *t)
{
    memset(t, 0, sizeof *t);
}

static int strtab_grow_slots(struct strtab *t)
{
    uint32_t n = t->nslots ? t->nslots * 2 : 1024;
    uint32_t *s = calloc(n, sizeof *s);
    if (!s)
        return -1;
    for (uint32_t id = 1; id <= t->count; id++) {
        uint32_t i = fnv1a(t->strs[id], t->lens[id]) & (n - 1);
        while (s[i])
            i = (i + 1) & (n - 1);
        s[i] = id;
    }
    free(t->slots);
    t->slots = s;
    t->nslots = n;
    return 0;
}

uint32_t strtab_intern(struct strtab *t, const char *s, size_t len)
{
    uint32_t h, i;

    if (len > 0xffff)
        len = 0xffff;
    if ((t->count + 1) * 2 >= t->nslots && strtab_grow_slots(t) != 0)
        return 0;
    h = fnv1a(s, len);
    for (i = h & (t->nslots - 1); t->slots[i]; i = (i + 1) & (t->nslots - 1)) {
        uint32_t id = t->slots[i];
        if (t->lens[id] == len && memcmp(t->strs[id], s, len) == 0)
            return id;
    }
    if (t->count + 2 > t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 1024;
        char **strs = realloc(t->strs, cap * sizeof *strs);
        if (!strs)
            return 0;
        t->strs = strs;
        uint16_t *lens = realloc(t->lens, cap * sizeof *lens);
        if (!lens)
            return 0;
        t->lens = lens;
        t->cap = cap;
    }
    char *copy = malloc(len + 1);
    if (!copy)
        return 0;
    memcpy(copy, s, len);
    copy[len] = '\0';
    uint32_t id = ++t->count;
    t->strs[id] = copy;
    t->lens[id] = (uint16_t)len;
    t->slots[i] = id;
    return id;
}

void strtab_free(struct strtab *t)
{
    for (uint32_t id = 1; id <= t->count; id++)
        free(t->strs[id]);
    free(t->strs);
    free(t->lens);
    free(t->slots);
    strtab_init(t);
}

int strtab_frame(const struct strtab *t, uint32_t from, uint32_t to, struct buf *out)
{
    size_t start, payload = 4;
    uint8_t tmp[8];

    if (to <= from)
        return 0;
    for (uint32_t id = from + 1; id <= to; id++)
        payload += 6 + t->lens[id];
    if (buf_reserve(out, PWP_HEADER_SIZE + payload) != 0)
        return -1;
    start = out->len;
    pwp_put_header(out->data + start, PWP_STRINGS, (uint32_t)payload);
    pwp_put_u32(out->data + start + PWP_HEADER_SIZE, to - from);
    out->len += PWP_HEADER_SIZE + 4;
    for (uint32_t id = from + 1; id <= to; id++) {
        pwp_put_u32(tmp, id);
        pwp_put_u16(tmp + 4, t->lens[id]);
        buf_append(out, tmp, 6);
        buf_append(out, t->strs[id], t->lens[id]);
    }
    return 0;
}

/* ------------------------------------------------------------------ JSON */

/* Find the value that follows "key": at the top level of `json`. */
static const char *json_find(const char *json, const char *key)
{
    size_t klen = strlen(key);
    int depth = 0;
    const char *p = json;

    while (*p) {
        if (*p == '{' || *p == '[') {
            depth++;
            p++;
        } else if (*p == '}' || *p == ']') {
            depth--;
            p++;
        } else if (*p == '"') {
            const char *s = ++p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1])
                    p++;
                p++;
            }
            size_t len = (size_t)(p - s);
            if (*p)
                p++;
            if (depth == 1 && len == klen && memcmp(s, key, klen) == 0) {
                while (isspace((unsigned char)*p))
                    p++;
                if (*p == ':') {
                    p++;
                    while (isspace((unsigned char)*p))
                        p++;
                    return p;
                }
            }
        } else {
            p++;
        }
    }
    return NULL;
}

int json_get_str(const char *json, const char *key, char *out, size_t outsz)
{
    const char *p = json_find(json, key);
    size_t n = 0;

    if (!p || *p != '"' || outsz == 0)
        return -1;
    for (p++; *p && *p != '"'; p++) {
        char c = *p;
        if (c == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'u': c = '?'; p += 4; break; /* not needed for commands */
            default:  c = *p; break;
            }
        }
        if (n + 1 < outsz)
            out[n++] = c;
    }
    out[n] = '\0';
    return 0;
}

int json_get_int(const char *json, const char *key, long long *out)
{
    const char *p = json_find(json, key);
    char *end;

    if (!p)
        return -1;
    errno = 0;
    *out = strtoll(p, &end, 10);
    return (end == p || errno) ? -1 : 0;
}

int json_get_bool(const char *json, const char *key, int *out)
{
    const char *p = json_find(json, key);

    if (!p)
        return -1;
    if (strncmp(p, "true", 4) == 0) { *out = 1; return 0; }
    if (strncmp(p, "false", 5) == 0) { *out = 0; return 0; }
    return -1;
}

/* ----------------------------------------------------------------- errno */

const char *errno_name(int err)
{
    switch (err) {
#define E(x) case x: return #x;
    E(EPERM) E(ENOENT) E(ESRCH) E(EINTR) E(EIO) E(ENXIO) E(E2BIG) E(ENOEXEC)
    E(EBADF) E(ECHILD) E(EAGAIN) E(ENOMEM) E(EACCES) E(EFAULT) E(EBUSY)
    E(EEXIST) E(EXDEV) E(ENODEV) E(ENOTDIR) E(EISDIR) E(EINVAL) E(ENFILE)
    E(EMFILE) E(ENOTTY) E(ETXTBSY) E(EFBIG) E(ENOSPC) E(ESPIPE) E(EROFS)
    E(EMLINK) E(EPIPE) E(ENAMETOOLONG) E(ENOSYS) E(ELOOP) E(ENOTSUP)
    E(EOVERFLOW) E(ETIMEDOUT) E(ECONNREFUSED) E(EHOSTUNREACH)
#if defined(EOPNOTSUPP) && EOPNOTSUPP != ENOTSUP
    E(EOPNOTSUPP)
#endif
#undef E
    default:
        return NULL;
    }
}

/* ----------------------------------------------------------------- clock */

int64_t clockconv_wall(const struct clockconv *c, uint64_t raw)
{
    /* 128-bit product: ticks * 1e9 overflows 64 bits after a few seconds. */
    __int128 d = (__int128)(int64_t)(raw - c->raw0);

    if (c->per_sec == 0)
        return c->wall0_ns;
    return c->wall0_ns + (int64_t)(d * 1000000000 / (__int128)c->per_sec);
}
