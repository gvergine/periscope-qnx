/*
 * PWP, the Periscope Wire Protocol: constants and little-endian helpers.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 *
 * Header-only and dependency-free so that other tools (the Qt GUI, scripts
 * ported to C) can include it. The normative description is docs/pwp.md.
 */
#ifndef PWP_PWP_H
#define PWP_PWP_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PWP_VERSION          1
#define PWP_DEFAULT_PORT     7770
#define PWP_MAGIC0           'P'
#define PWP_MAGIC1           'W'
#define PWP_HEADER_SIZE      8
#define PWP_MAX_PAYLOAD      (16u * 1024u * 1024u)

/*
 * Capture files (.pscap): these 8 bytes, then HELLO, STRINGS and EVENTS
 * frames as a daemon sends them. A HELLO starts a new string-id stream.
 * periscoped -f writes its spool in this format; the GUI saves and opens it.
 */
#define PWP_CAPTURE_MAGIC     "PSCAP1\n"   /* 7 chars + the NUL = 8 bytes */
#define PWP_CAPTURE_MAGIC_LEN 8

/* Frame types. Unknown types must be skipped by length. */
enum pwp_frame_type {
    PWP_HELLO   = 1, /* both ways, JSON */
    PWP_COMMAND = 2, /* client to daemon, JSON */
    PWP_REPLY   = 3, /* daemon to client, JSON */
    PWP_STRINGS = 4, /* daemon to client, binary string table entries */
    PWP_EVENTS  = 5, /* daemon to client, binary event records */
    PWP_STATUS  = 6  /* daemon to client, JSON */
};

/* Event types. */
enum pwp_event_type {
    PWP_EV_OPEN = 1
};

/* Calls that produce PWP_EV_OPEN. */
enum pwp_call {
    PWP_CALL_OPEN    = 1,
    PWP_CALL_OPENAT  = 2,
    PWP_CALL_CREAT   = 3,
    PWP_CALL_FOPEN   = 4,
    PWP_CALL_FREOPEN = 5,
    PWP_CALL_OPENDIR = 6,
    PWP_CALL_SOPEN   = 7, /* QNX */
    PWP_CALL_OPEN_EXT = 8 /* QNX */
};

/* Highest call id this header knows. Clients show other ids as numbers. */
#define PWP_CALL_LAST    PWP_CALL_OPEN_EXT

/* Portable open flags. Target-specific O_* values are mapped to these. */
#define PWP_O_ACCMODE    0x0003u
#define PWP_O_RDONLY     0x0000u
#define PWP_O_WRONLY     0x0001u
#define PWP_O_RDWR       0x0002u
#define PWP_O_CREAT      0x0100u
#define PWP_O_EXCL       0x0200u
#define PWP_O_TRUNC      0x0400u
#define PWP_O_APPEND     0x0800u
#define PWP_O_NONBLOCK   0x1000u
#define PWP_O_DIRECTORY  0x2000u
#define PWP_O_CLOEXEC    0x4000u
#define PWP_O_NOFOLLOW   0x8000u
#define PWP_O_SYNC       0x10000u

/*
 * EVENTS payload: u32 count, u16 record_size, u16 record_version, then
 * `count` records of `record_size` bytes. Readers ignore bytes past the
 * fields they know, so record_size can grow in later versions.
 */
#define PWP_EVENTS_HEADER    8
#define PWP_EVENT_V1_SIZE    48
#define PWP_EVENT_V2_SIZE    52   /* v2 appends ppid */
#define PWP_EVENT_SIZE       PWP_EVENT_V2_SIZE
#define PWP_EVENT_VERSION    2

struct pwp_event {
    int64_t  t_ns;        /* wall clock, ns since the Unix epoch */
    int32_t  pid;
    int32_t  tid;
    uint16_t type;        /* enum pwp_event_type */
    uint16_t call;        /* enum pwp_call */
    int32_t  result;      /* fd, 0 for FILE/DIR success, -1 on failure */
    int32_t  err;         /* target errno value, 0 on success */
    uint32_t flags;       /* PWP_O_* */
    uint32_t mode;        /* creation mode bits */
    uint32_t path_id;     /* string id of the path */
    uint32_t name_id;     /* string id of the process name */
    uint32_t err_name_id; /* string id of the errno name ("EACCES"), 0 if none */
    int32_t  ppid;        /* v2: parent PID, 0 if unknown or from a v1 record */
};

/*
 * STRINGS payload: u32 count, then per entry u32 id, u16 length, bytes.
 * Id 0 is never used and means "no string".
 */

/* ------------------------------------------------- little-endian helpers */

static inline void pwp_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
}

static inline void pwp_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static inline void pwp_put_u64(uint8_t *p, uint64_t v)
{
    pwp_put_u32(p, (uint32_t)v); pwp_put_u32(p + 4, (uint32_t)(v >> 32));
}

static inline uint16_t pwp_get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t pwp_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t pwp_get_u64(const uint8_t *p)
{
    return (uint64_t)pwp_get_u32(p) | ((uint64_t)pwp_get_u32(p + 4) << 32);
}

/* Frame header: 'P' 'W' version type, u32 payload length. */
static inline void pwp_put_header(uint8_t *p, uint8_t type, uint32_t len)
{
    p[0] = PWP_MAGIC0; p[1] = PWP_MAGIC1; p[2] = PWP_VERSION; p[3] = type;
    pwp_put_u32(p + 4, len);
}

/* Returns 0 when the header is valid, -1 otherwise. */
static inline int pwp_parse_header(const uint8_t *p, uint8_t *type, uint32_t *len)
{
    if (p[0] != PWP_MAGIC0 || p[1] != PWP_MAGIC1)
        return -1;
    *type = p[3];
    *len = pwp_get_u32(p + 4);
    return *len <= PWP_MAX_PAYLOAD ? 0 : -1;
}

static inline void pwp_put_event(uint8_t *p, const struct pwp_event *e)
{
    pwp_put_u64(p + 0, (uint64_t)e->t_ns);
    pwp_put_u32(p + 8, (uint32_t)e->pid);
    pwp_put_u32(p + 12, (uint32_t)e->tid);
    pwp_put_u16(p + 16, e->type);
    pwp_put_u16(p + 18, e->call);
    pwp_put_u32(p + 20, (uint32_t)e->result);
    pwp_put_u32(p + 24, (uint32_t)e->err);
    pwp_put_u32(p + 28, e->flags);
    pwp_put_u32(p + 32, e->mode);
    pwp_put_u32(p + 36, e->path_id);
    pwp_put_u32(p + 40, e->name_id);
    pwp_put_u32(p + 44, e->err_name_id);
    pwp_put_u32(p + 48, (uint32_t)e->ppid);
}

/* Decode one record of `size` bytes (the EVENTS header's record size). */
static inline void pwp_get_event(const uint8_t *p, uint16_t size, struct pwp_event *e)
{
    e->t_ns = (int64_t)pwp_get_u64(p + 0);
    e->pid = (int32_t)pwp_get_u32(p + 8);
    e->tid = (int32_t)pwp_get_u32(p + 12);
    e->type = pwp_get_u16(p + 16);
    e->call = pwp_get_u16(p + 18);
    e->result = (int32_t)pwp_get_u32(p + 20);
    e->err = (int32_t)pwp_get_u32(p + 24);
    e->flags = pwp_get_u32(p + 28);
    e->mode = pwp_get_u32(p + 32);
    e->path_id = pwp_get_u32(p + 36);
    e->name_id = pwp_get_u32(p + 40);
    e->err_name_id = pwp_get_u32(p + 44);
    e->ppid = size >= PWP_EVENT_V2_SIZE ? (int32_t)pwp_get_u32(p + 48) : 0;
}

static inline const char *pwp_call_name(uint16_t call)
{
    switch (call) {
    case PWP_CALL_OPEN:    return "open";
    case PWP_CALL_OPENAT:  return "openat";
    case PWP_CALL_CREAT:   return "creat";
    case PWP_CALL_FOPEN:   return "fopen";
    case PWP_CALL_FREOPEN: return "freopen";
    case PWP_CALL_OPENDIR: return "opendir";
    case PWP_CALL_SOPEN:   return "sopen";
    case PWP_CALL_OPEN_EXT: return "open_ext";
    default:               return "?";
    }
}

#ifdef __cplusplus
}
#endif

#endif /* PWP_PWP_H */
