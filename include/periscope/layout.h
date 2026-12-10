/*
 * Periscope shared-memory layout.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 *
 * Three kinds of shared-memory objects connect the lens (libperiscope.so,
 * loaded into every traced process) and the daemon (periscoped):
 *
 *   /periscope/ctl         control block: daemon writes, every lens reads
 *   /periscope/reg         registration table: each lens claims one PID slot
 *   /periscope/ring.<pid>  one ring buffer per watched process
 *
 * On QNX they appear under /dev/shmem/periscope/ (procnto creates the
 * directory). glibc's shm_open rejects names with an inner '/', so on Linux
 * the names are flat (/periscope.ctl, ...) and appear in /dev/shm.
 * Debug builds only: the registration table and rings are world-writable.
 */
#ifndef PERISCOPE_LAYOUT_H
#define PERISCOPE_LAYOUT_H

#include <stdint.h>
#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __QNXNTO__
#define PSC_SHM_PREFIX        "/periscope/"
#define PSC_SHM_DIR           "/dev/shmem/periscope"
#define PSC_RING_FILE_PREFIX  "ring."            /* entries of PSC_SHM_DIR */
#else
#define PSC_SHM_PREFIX        "/periscope."
#define PSC_SHM_DIR           "/dev/shm"
#define PSC_RING_FILE_PREFIX  "periscope.ring."
#endif
#define PSC_LENS_SONAME       "libperiscope.so"
#define PSC_CTL_NAME          PSC_SHM_PREFIX "ctl"
#define PSC_REG_NAME          PSC_SHM_PREFIX "reg"
#define PSC_RING_NAME_FMT     PSC_SHM_PREFIX "ring.%d"

#define PSC_CTL_MAGIC         0x4c544350u /* "PCTL" */
#define PSC_REG_MAGIC         0x47455250u /* "PREG" */
#define PSC_RING_MAGIC        0x474e5250u /* "PRNG" */
#define PSC_LAYOUT_VERSION    3u

#define PSC_MAX_WATCH         64
#define PSC_NAME_MAX          64
#define PSC_REG_SLOTS         1024
#define PSC_PATH_MAX          1024   /* longer paths are truncated */

/* Generation value meaning "this daemon is gone; detach and retry". */
#define PSC_GEN_DEAD          UINT64_MAX

/* ---------------------------------------------------------------- control */

enum psc_match_kind {
    PSC_MATCH_NONE = 0,     /* free table entry */
    PSC_MATCH_PID  = 1,     /* match one process ID */
    PSC_MATCH_NAME = 2      /* match the executable's base name */
};

/* Call families a watch entry can select (call_mask). */
#define PSC_FAMILY_OPEN       (1u << 0)
#define PSC_FAMILY_ALL        0xffffffffu

/* Watch entry flags. */
#define PSC_WF_FAILURES_ONLY  (1u << 0)

struct psc_watch {
    uint32_t kind;          /* enum psc_match_kind */
    uint32_t flags;         /* PSC_WF_* */
    uint32_t call_mask;     /* PSC_FAMILY_* */
    int32_t  pid;           /* PSC_MATCH_PID */
    uint32_t ring_kb;       /* ring size for matching processes, 0 = default */
    uint32_t reserved;
    char     name[PSC_NAME_MAX]; /* PSC_MATCH_NAME, NUL-terminated */
};

/*
 * The daemon updates the watch table like a seqlock: it makes generation odd,
 * edits the table, then makes it even again. A lens copies the table only
 * while generation is even and unchanged across the copy.
 */
struct psc_ctl {
    uint32_t magic;
    uint32_t version;
    _Atomic uint64_t generation;
    int32_t  daemon_pid;
    uint32_t default_ring_kb;
    struct psc_watch watch[PSC_MAX_WATCH];
};

/* ----------------------------------------------------------- registration */

/* A lens claims a slot by compare-and-swap from 0 to its PID. */
struct psc_reg {
    uint32_t magic;
    uint32_t version;
    _Atomic int32_t pid[PSC_REG_SLOTS];
};

/* ------------------------------------------------------------------- ring */

/*
 * Many writers (the threads of one process), one reader (the daemon).
 * Records are variable length, 8-byte aligned, never split across the end of
 * the data area: a writer that would wrap first fills the tail with a PAD
 * record. A record becomes visible when its header's COMMIT bit is set. The
 * reader zeroes every byte it consumes before advancing `read`, so stale
 * bytes can never look committed.
 */
struct psc_ring_hdr {
    uint32_t magic;
    uint32_t version;
    int32_t  pid;
    int32_t  ppid;
    uint32_t capacity;      /* bytes in the data area, multiple of 8 */
    uint32_t data_offset;   /* from the start of this header */
    char     name[PSC_NAME_MAX];
    _Atomic uint64_t reserve;   /* total bytes ever reserved by writers */
    _Atomic uint64_t read;      /* total bytes ever consumed by the reader */
    _Atomic uint64_t dropped;   /* events dropped because the ring was full */
    _Atomic uint64_t written;   /* events committed */
};

#define PSC_RING_DATA_OFFSET  256u
#define PSC_RING_DEFAULT_KB   128u
#define PSC_RING_MIN_KB       8u
#define PSC_RING_MAX_KB       16384u

#define PSC_REC_COMMIT        0x80000000u
#define PSC_REC_SIZE_MASK     0x7fffffffu

enum psc_rec_type {
    PSC_REC_PAD  = 0,
    PSC_REC_OPEN = 1
};

struct psc_rec {
    _Atomic uint32_t size_commit; /* record size in bytes | PSC_REC_COMMIT */
    uint16_t type;                /* enum psc_rec_type */
    uint16_t reserved;
};

/* Which libc entry point produced an open record. Same values as PWP. */
enum psc_call {
    PSC_CALL_OPEN    = 1,
    PSC_CALL_OPENAT  = 2,
    PSC_CALL_CREAT   = 3,
    PSC_CALL_FOPEN   = 4,
    PSC_CALL_FREOPEN = 5,
    PSC_CALL_OPENDIR = 6,
    PSC_CALL_SOPEN   = 7,
    PSC_CALL_OPEN_EXT = 8
};

struct psc_rec_open {
    struct psc_rec rec;
    uint64_t t_raw;         /* ClockCycles() on QNX, CLOCK_MONOTONIC ns elsewhere */
    int32_t  tid;
    uint16_t call;          /* enum psc_call */
    uint16_t path_len;      /* bytes in path[], no NUL */
    int32_t  result;        /* fd, 0 for FILE and DIR successes, -1 on failure */
    int32_t  err;           /* errno on failure, else 0 (target OS numbering) */
    uint32_t flags;         /* PWP_O_* (portable open flags) */
    uint32_t mode;          /* creation mode bits */
    int32_t  dirfd;         /* openat only, else -100 */
    uint32_t reserved;
    char     path[];        /* path_len bytes, then padding to 8 */
};

#define PSC_ALIGN8(n)         (((n) + 7u) & ~7u)

_Static_assert(sizeof(struct psc_rec) == 8, "record header must be 8 bytes");
_Static_assert(sizeof(struct psc_ring_hdr) <= PSC_RING_DATA_OFFSET, "ring header too big");
_Static_assert(sizeof(struct psc_rec_open) % 8 == 0, "open record must be 8-byte aligned");

#ifdef __cplusplus
}
#endif

#endif /* PERISCOPE_LAYOUT_H */
