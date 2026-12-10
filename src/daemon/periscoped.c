/*
 * periscoped: owns the Periscope shared memory and serves one GUI over PWP.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/syspage.h>
#endif

#include "periscope/layout.h"
#include "pwp/pwp.h"
#include "../common/ring.h"
#include "util.h"

#define PERISCOPED_VERSION   "0.1.0"
#define DRAIN_INTERVAL_MS    5
#define HOUSEKEEP_NS         1000000000ull
#define EVENTS_PER_FRAME     4096
#define MAX_OUTBUF           (64u * 1024u * 1024u)
#define MAX_PRESETS          16

struct ring_slot {
    int32_t pid;
    struct psc_ring_hdr *h;
    size_t size;
    uint32_t name_id;
};

struct preset {
    char name[PSC_NAME_MAX];
    int failures_only;
};

static struct {
    /* options */
    const char *addr;
    int port;
    size_t spool_max;
    const char *spool_path;   /* -f: spool to this file instead of memory */
    uint32_t ring_kb;
    int verbose;
    int background;           /* -b */
    struct preset presets[MAX_PRESETS];
    int npresets;

    /* shared memory */
    struct psc_ctl *ctl;
    struct psc_reg *reg;
    struct ring_slot slots[PSC_REG_SLOTS];

    /* network */
    int lfd;
    int cfd;
    struct buf in;
    struct buf out;

    /* data */
    struct strtab strs;
    struct buf pending;       /* encoded events waiting for a frame */
    uint32_t npending;
    struct buf spool;         /* frames kept while no client is connected */
    uint64_t spool_dropped;
    int spool_fd;             /* -f spool file, or -1 */
    size_t spool_hdr;         /* bytes of magic + HELLO at its start */
    size_t spool_size;
    uint32_t spool_strs;      /* string ids already written to it */
    uint64_t events_total;
    struct clockconv clock;   /* lens timestamps to wall time */
} D;

static volatile sig_atomic_t g_stop;

static void logv(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logv(const char *fmt, ...)
{
    va_list ap;
    if (!D.verbose)
        return;
    va_start(ap, fmt);
    fputs("periscoped: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void die(const char *what)
{
    fprintf(stderr, "periscoped: %s: %s\n", what, strerror(errno));
    exit(1);
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int64_t wall_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* Anchor the conversion of lens timestamps (see now_raw() in the lens). */
static void clock_setup(void)
{
#ifdef __QNXNTO__
    D.clock.raw0 = ClockCycles();
    D.clock.per_sec = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
#else
    D.clock.raw0 = mono_ns();
    D.clock.per_sec = 1000000000ull;
#endif
    D.clock.wall0_ns = wall_ns();
}

static int pid_alive(int32_t pid)
{
    return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
}

/* ---------------------------------------------------------- shared memory */

/* Tell lenses still attached to a previous daemon's block to let go. */
static void retire_old_ctl(void)
{
    int fd = shm_open(PSC_CTL_NAME, O_RDWR, 0);
    if (fd < 0)
        return;
    struct psc_ctl *old = mmap(NULL, sizeof *old, PROT_READ | PROT_WRITE,
                               MAP_SHARED, fd, 0);
    close(fd);
    if (old != MAP_FAILED) {
        if (old->magic == PSC_CTL_MAGIC)
            atomic_store(&old->generation, PSC_GEN_DEAD);
        munmap(old, sizeof *old);
    }
}

static void *create_shm(const char *name, size_t size, mode_t mode)
{
    int fd;
    void *p;

    shm_unlink(name);
    fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, mode);
    if (fd < 0)
        die(name);
    fchmod(fd, mode);
    if (ftruncate(fd, (off_t)size) != 0)
        die("ftruncate");
    p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        die("mmap");
    return p;
}

/*
 * Remove the rings of processes that are gone. The daemon releases a ring
 * when its process exits, but not one whose process outlived the daemon.
 * Rings of live processes stay: their lens reuses them on re-attach.
 */
static void sweep_rings(void)
{
    const size_t plen = strlen(PSC_RING_FILE_PREFIX);
    DIR *d = opendir(PSC_SHM_DIR);
    struct dirent *de;

    while (d && (de = readdir(d)) != NULL) {
        char name[64], *end;
        long pid;

        if (strncmp(de->d_name, PSC_RING_FILE_PREFIX, plen) != 0)
            continue;
        pid = strtol(de->d_name + plen, &end, 10);
        if (*end || pid <= 0 || pid_alive((int32_t)pid))
            continue;
        snprintf(name, sizeof name, PSC_RING_NAME_FMT, (int)pid);
        if (shm_unlink(name) == 0)
            logv("stale ring of process %ld removed", pid);
    }
    if (d)
        closedir(d);
}

static void setup_shm(void)
{
    retire_old_ctl();
    sweep_rings();

    D.reg = create_shm(PSC_REG_NAME, sizeof *D.reg, 0666);
    D.reg->version = PSC_LAYOUT_VERSION;
    atomic_thread_fence(memory_order_release);
    D.reg->magic = PSC_REG_MAGIC;

    D.ctl = create_shm(PSC_CTL_NAME, sizeof *D.ctl, 0644);
    D.ctl->version = PSC_LAYOUT_VERSION;
    D.ctl->daemon_pid = (int32_t)getpid();
    D.ctl->default_ring_kb = D.ring_kb;
    atomic_store(&D.ctl->generation, 2);
    atomic_thread_fence(memory_order_release);
    D.ctl->magic = PSC_CTL_MAGIC;
}

static void teardown_shm(void)
{
    atomic_store(&D.ctl->generation, PSC_GEN_DEAD);
    for (int i = 0; i < PSC_REG_SLOTS; i++)
        if (D.slots[i].h)
            munmap(D.slots[i].h, D.slots[i].size);
    shm_unlink(PSC_CTL_NAME);
    shm_unlink(PSC_REG_NAME);
    sweep_rings();
}

/* Seqlock-style edit of the watch table. */
static void ctl_begin(void) { atomic_fetch_add(&D.ctl->generation, 1); }
static void ctl_end(void)   { atomic_fetch_add(&D.ctl->generation, 1); }

static int find_watch(uint32_t kind, int32_t pid, const char *name)
{
    for (int i = 0; i < PSC_MAX_WATCH; i++) {
        const struct psc_watch *w = &D.ctl->watch[i];
        if (w->kind != kind)
            continue;
        if (kind == PSC_MATCH_NONE)
            return i;
        if (kind == PSC_MATCH_PID && w->pid == pid)
            return i;
        if (kind == PSC_MATCH_NAME && strncmp(w->name, name, PSC_NAME_MAX) == 0)
            return i;
    }
    return -1;
}

static int set_watch(uint32_t kind, int32_t pid, const char *name,
                     int failures_only, uint32_t ring_kb)
{
    int i = find_watch(kind, pid, name);

    if (i < 0)
        i = find_watch(PSC_MATCH_NONE, 0, "");
    if (i < 0)
        return -1;
    ctl_begin();
    struct psc_watch *w = &D.ctl->watch[i];
    memset(w, 0, sizeof *w);
    w->kind = kind;
    w->pid = pid;
    w->flags = failures_only ? PSC_WF_FAILURES_ONLY : 0;
    w->call_mask = PSC_FAMILY_ALL;
    w->ring_kb = ring_kb;
    if (name)
        strncpy(w->name, name, PSC_NAME_MAX - 1);
    ctl_end();
    return 0;
}

static int clear_watch(uint32_t kind, int32_t pid, const char *name)
{
    int i = find_watch(kind, pid, name);
    if (i < 0)
        return -1;
    ctl_begin();
    memset(&D.ctl->watch[i], 0, sizeof D.ctl->watch[i]);
    ctl_end();
    return 0;
}

/* ------------------------------------------------------------- draining */

static void flush_pending(void);

static void on_record(const struct psc_rec *rec, uint32_t size, void *ud)
{
    const struct ring_slot *s = ud;
    const struct psc_rec_open *r = (const struct psc_rec_open *)rec;
    struct pwp_event e;
    uint8_t enc[PWP_EVENT_SIZE];
    const char *en;

    if (rec->type != PSC_REC_OPEN || size < sizeof *r ||
        sizeof *r + r->path_len > size)
        return;

    memset(&e, 0, sizeof e);
    e.t_ns = clockconv_wall(&D.clock, r->t_raw);
    e.pid = s->pid;
    e.tid = r->tid;
    e.type = PWP_EV_OPEN;
    e.call = r->call;
    e.result = r->result;
    e.err = r->err;
    e.flags = r->flags;
    e.mode = r->mode;
    e.path_id = strtab_intern(&D.strs, r->path, r->path_len);
    e.name_id = s->name_id;
    e.ppid = s->h->ppid;   /* the lens sets it on every exec */
    en = r->err ? errno_name(r->err) : NULL;
    e.err_name_id = en ? strtab_intern(&D.strs, en, strlen(en)) : 0;

    pwp_put_event(enc, &e);
    buf_append(&D.pending, enc, sizeof enc);
    D.npending++;
    D.events_total++;
    if (D.npending >= EVENTS_PER_FRAME)
        flush_pending();
}

static int map_ring(struct ring_slot *s, int32_t pid)
{
    char name[64];
    struct stat st;
    int fd;
    void *p;

    snprintf(name, sizeof name, PSC_RING_NAME_FMT, (int)pid);
    fd = shm_open(name, O_RDWR, 0);
    if (fd < 0)
        return -1;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < PSC_RING_DATA_OFFSET) {
        close(fd);
        return -1;
    }
    p = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return -1;
    if (psc_ring_check(p, (size_t)st.st_size) != 0 || ((struct psc_ring_hdr *)p)->pid != pid) {
        munmap(p, (size_t)st.st_size);
        return -1;
    }
    s->pid = pid;
    s->h = p;
    s->size = (size_t)st.st_size;
    s->name_id = strtab_intern(&D.strs, s->h->name, strnlen(s->h->name, PSC_NAME_MAX));
    logv("ring of %s[%d] mapped, %u KB", s->h->name, (int)pid, s->h->capacity / 1024);
    return 0;
}

static void unmap_ring(struct ring_slot *s)
{
    if (s->h)
        munmap(s->h, s->size);
    memset(s, 0, sizeof *s);
}

static void drain_all(void)
{
    for (int i = 0; i < PSC_REG_SLOTS; i++) {
        int32_t pid = atomic_load_explicit(&D.reg->pid[i], memory_order_acquire);
        struct ring_slot *s = &D.slots[i];

        if (pid == 0) {
            if (s->h)
                unmap_ring(s);
            continue;
        }
        if (s->h && s->pid != pid)
            unmap_ring(s);
        if (!s->h && map_ring(s, pid) != 0)
            continue;
        psc_ring_drain(s->h, on_record, s, (size_t)-1);
    }
    flush_pending();
}

/* Free the slots and rings of processes that have exited. */
static void reap(void)
{
    for (int i = 0; i < PSC_REG_SLOTS; i++) {
        int32_t pid = atomic_load(&D.reg->pid[i]);
        struct ring_slot *s = &D.slots[i];
        char name[64];

        if (pid == 0 || pid_alive(pid)) {
            /* A process may exec into a new program with the same PID. */
            if (s->h && (s->name_id == 0 ||
                          strncmp(D.strs.strs[s->name_id], s->h->name, PSC_NAME_MAX) != 0))
                s->name_id = strtab_intern(&D.strs, s->h->name,
                                           strnlen(s->h->name, PSC_NAME_MAX));
            continue;
        }
        if (s->h)
            psc_ring_drain(s->h, on_record, s, (size_t)-1);
        unmap_ring(s);
        snprintf(name, sizeof name, PSC_RING_NAME_FMT, (int)pid);
        shm_unlink(name);
        int32_t expected = pid;
        atomic_compare_exchange_strong(&D.reg->pid[i], &expected, 0);
        logv("process %d exited, ring released", (int)pid);
    }
    flush_pending();
}

/* ------------------------------------------------------------- output */

static int client_ready(void)
{
    return D.cfd >= 0;
}

static void send_frame(uint8_t type, const void *payload, size_t len)
{
    uint8_t hdr[PWP_HEADER_SIZE];
    pwp_put_header(hdr, type, (uint32_t)len);
    buf_append(&D.out, hdr, sizeof hdr);
    buf_append(&D.out, payload, len);
}

static void send_json(uint8_t type, struct buf *json)
{
    send_frame(type, json->data, json->len);
}

/* Send strings the client has not seen yet. */
static void sync_strings(void)
{
    if (client_ready() && D.strs.count > D.strs.sent) {
        strtab_frame(&D.strs, D.strs.sent, D.strs.count, &D.out);
        D.strs.sent = D.strs.count;
    }
}

/* ------------------------------------------------------------ file spool */

static void hello_json(struct buf *j);

/*
 * With -f, frames kept while no client is connected go to a file in the
 * capture format (pwp.h): magic, HELLO, then STRINGS before the EVENTS that
 * use them. It is self-contained, so a boot trace can be read with
 * `pwpdump -r` or opened in the GUI even if no client ever connected.
 */
static int write_all(int fd, const void *p, size_t n)
{
    const uint8_t *b = p;

    while (n > 0) {
        ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return -1;
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

/* Keep the previous run's spool as <file>.1 and start a new one. */
static void spool_open(void)
{
    char old[PATH_MAX];
    struct buf b = {0}, j = {0};
    uint8_t h[PWP_HEADER_SIZE];

    snprintf(old, sizeof old, "%s.1", D.spool_path);
    if (rename(D.spool_path, old) == 0)
        logv("previous spool kept as %s", old);
    D.spool_fd = open(D.spool_path, O_RDWR | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    if (D.spool_fd < 0)
        die(D.spool_path);
    hello_json(&j);
    pwp_put_header(h, PWP_HELLO, (uint32_t)j.len);
    buf_append(&b, PWP_CAPTURE_MAGIC, PWP_CAPTURE_MAGIC_LEN);
    buf_append(&b, h, sizeof h);
    buf_append(&b, j.data, j.len);
    if (write_all(D.spool_fd, b.data, b.len) != 0)
        die(D.spool_path);
    D.spool_hdr = D.spool_size = b.len;
    D.spool_strs = 0;
    buf_free(&b);
    buf_free(&j);
}

/* Append one EVENTS frame, preceded by the strings the file lacks. */
static void spool_put(const uint8_t *hdr, size_t hlen)
{
    struct buf b = {0};

    if (D.strs.count > D.spool_strs)
        strtab_frame(&D.strs, D.spool_strs, D.strs.count, &b);
    buf_append(&b, hdr, hlen);
    buf_append(&b, D.pending.data, D.pending.len);
    if (D.spool_size + b.len > D.spool_max || write_all(D.spool_fd, b.data, b.len) != 0) {
        /* Full, or a write error: drop, and never leave half a frame. */
        if (ftruncate(D.spool_fd, (off_t)D.spool_size) != 0)
            logv("spool: %s", strerror(errno));
        D.spool_dropped += D.npending;
    } else {
        D.spool_size += b.len;
        D.spool_strs = D.strs.count;
    }
    buf_free(&b);
}

/* Queue the spooled frames (after the file's HELLO) to the client, then empty it. */
static void spool_replay(void)
{
    size_t n = D.spool_size - D.spool_hdr;

    if (n > 0 && buf_reserve(&D.out, n) == 0) {
        if (pread(D.spool_fd, D.out.data + D.out.len, n, (off_t)D.spool_hdr) == (ssize_t)n)
            D.out.len += n;
        else
            logv("spool: cannot read back %zu bytes", n);
    }
    if (ftruncate(D.spool_fd, (off_t)D.spool_hdr) != 0)
        logv("spool: %s", strerror(errno));
    D.spool_size = D.spool_hdr;
    D.spool_strs = 0;
}

static void flush_pending(void)
{
    uint8_t hdr[PWP_HEADER_SIZE + PWP_EVENTS_HEADER];
    uint32_t payload;
    struct buf *dst;

    if (D.npending == 0)
        return;
    payload = PWP_EVENTS_HEADER + (uint32_t)D.pending.len;
    pwp_put_header(hdr, PWP_EVENTS, payload);
    pwp_put_u32(hdr + PWP_HEADER_SIZE, D.npending);
    pwp_put_u16(hdr + PWP_HEADER_SIZE + 4, PWP_EVENT_SIZE);
    pwp_put_u16(hdr + PWP_HEADER_SIZE + 6, PWP_EVENT_VERSION);

    if (client_ready()) {
        sync_strings();
        dst = &D.out;
    } else if (D.spool_fd >= 0) {
        spool_put(hdr, sizeof hdr);
        dst = NULL;
    } else if (D.spool.len + sizeof hdr + D.pending.len <= D.spool_max) {
        dst = &D.spool;
    } else {
        D.spool_dropped += D.npending;
        dst = NULL;
    }
    if (dst) {
        buf_append(dst, hdr, sizeof hdr);
        buf_append(dst, D.pending.data, D.pending.len);
    }
    D.pending.len = 0;
    D.npending = 0;
}

static void hello_json(struct buf *j)
{
    struct utsname u;

    uname(&u);
    buf_printf(j, "{\"proto\":%d,\"daemon\":\"periscoped " PERISCOPED_VERSION "\","
               "\"os\":", PWP_VERSION);
    buf_json_str(j, u.sysname);
    buf_printf(j, ",\"arch\":");
    buf_json_str(j, u.machine);
    buf_printf(j, ",\"node\":");
    buf_json_str(j, u.nodename);
    buf_printf(j, ",\"pid\":%d}", (int)getpid());
}

static void send_hello(void)
{
    struct buf j = {0};

    hello_json(&j);
    send_json(PWP_HELLO, &j);
    buf_free(&j);
}

static void send_status(void)
{
    struct buf j = {0};
    int first = 1;

    if (!client_ready())
        return;
    buf_printf(&j, "{\"events_total\":%llu,\"spool_dropped\":%llu,\"rings\":[",
               (unsigned long long)D.events_total,
               (unsigned long long)D.spool_dropped);
    for (int i = 0; i < PSC_REG_SLOTS; i++) {
        const struct ring_slot *s = &D.slots[i];
        if (!s->h)
            continue;
        buf_printf(&j, "%s{\"pid\":%d,\"name\":", first ? "" : ",", (int)s->pid);
        buf_json_str(&j, s->h->name);
        buf_printf(&j, ",\"dropped\":%llu,\"written\":%llu,\"fill\":%u}",
                   (unsigned long long)atomic_load(&s->h->dropped),
                   (unsigned long long)atomic_load(&s->h->written),
                   psc_ring_fill_pct(s->h));
        first = 0;
    }
    buf_printf(&j, "]}");
    send_json(PWP_STATUS, &j);
    buf_free(&j);
}

/* ------------------------------------------------------------- commands */

static int read_proc_name(int pid, char *out, size_t outsz)
{
    char path[64], buf[512];
    ssize_t n;
    int fd;

#ifdef __QNXNTO__
    snprintf(path, sizeof path, "/proc/%d/exefile", pid);
#else
    snprintf(path, sizeof path, "/proc/%d/comm", pid);
#endif
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return -1;
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\0'))
        buf[--n] = '\0';
    const char *base = strrchr(buf, '/');
    base = base ? base + 1 : buf;
    n = (ssize_t)strnlen(base, outsz - 1);
    memcpy(out, base, (size_t)n);
    out[n] = '\0';
    return 0;
}

/*
 * Parent PID and whether the lens is mapped into a process, from /proc.
 * *lens is -1 when the mappings cannot be read (permissions).
 */
#ifdef __QNXNTO__
static void proc_details(int pid, int32_t *ppid, int *lens)
{
    char path[64];
    procfs_info info;
    procfs_mapinfo *maps = NULL;
    struct {
        procfs_debuginfo info;
        char buf[PATH_MAX];
    } dbg;
    int fd, n = 0;

    *ppid = 0;
    *lens = -1;
    snprintf(path, sizeof path, "/proc/%d/ctl", pid);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return;
    if (devctl(fd, DCMD_PROC_INFO, &info, sizeof info, NULL) == EOK)
        *ppid = info.parent;
    /* Count the mappings, fetch them, then name each ELF object once. */
    if (devctl(fd, DCMD_PROC_MAPINFO, NULL, 0, &n) == EOK && n > 0 &&
        (maps = malloc((size_t)n * sizeof *maps)) != NULL &&
        devctl(fd, DCMD_PROC_MAPINFO, maps, (size_t)n * sizeof *maps, &n) == EOK) {
        *lens = 0;
        for (int i = 0; i < n && !*lens; i++) {
            const char *base;

            /* One lookup per object: its segments are adjacent and share an
             * inode. (Not offset 0: files in the IFS report their offset in
             * the boot image.) */
            if (!(maps[i].flags & MAP_ELF) ||
                (i > 0 && maps[i].ino == maps[i - 1].ino && maps[i].dev == maps[i - 1].dev))
                continue;
            memset(&dbg, 0, sizeof dbg);
            dbg.info.vaddr = maps[i].vaddr;
            if (devctl(fd, DCMD_PROC_MAPDEBUG, &dbg, sizeof dbg, NULL) != EOK)
                continue;
            base = strrchr(dbg.info.path, '/');
            base = base ? base + 1 : dbg.info.path;
            *lens = strcmp(base, PSC_LENS_SONAME) == 0;
        }
    }
    free(maps);
    close(fd);
}
#else
static void proc_details(int pid, int32_t *ppid, int *lens)
{
    char path[64], line[512];
    FILE *f;

    *ppid = 0;
    *lens = -1;
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    if ((f = fopen(path, "r")) != NULL) {
        /* "pid (comm) state ppid ...": comm may hold spaces and ')' */
        if (fgets(line, sizeof line, f)) {
            char *p = strrchr(line, ')');
            int pp;
            if (p && sscanf(p + 1, " %*c %d", &pp) == 1)
                *ppid = pp;
        }
        fclose(f);
    }
    snprintf(path, sizeof path, "/proc/%d/maps", pid);
    if ((f = fopen(path, "r")) != NULL) {
        *lens = 0;
        while (!*lens && fgets(line, sizeof line, f))
            *lens = strstr(line, "/" PSC_LENS_SONAME) != NULL;
        fclose(f);
    }
}
#endif

static int registered(int pid)
{
    for (int i = 0; i < PSC_REG_SLOTS; i++)
        if (atomic_load(&D.reg->pid[i]) == pid)
            return 1;
    return 0;
}

static int watched_by_table(int pid, const char *name)
{
    for (int i = 0; i < PSC_MAX_WATCH; i++) {
        const struct psc_watch *w = &D.ctl->watch[i];
        if ((w->kind == PSC_MATCH_PID && w->pid == pid) ||
            (w->kind == PSC_MATCH_NAME && strncmp(w->name, name, PSC_NAME_MAX) == 0))
            return 1;
    }
    return 0;
}

static void reply_processes(struct buf *j)
{
    DIR *d = opendir("/proc");
    struct dirent *de;
    int first = 1;

    buf_printf(j, ",\"processes\":[");
    while (d && (de = readdir(d)) != NULL) {
        char *end;
        long pid = strtol(de->d_name, &end, 10);
        char name[PSC_NAME_MAX];
        int32_t ppid;
        int lens;

        if (*end || pid <= 0 || read_proc_name((int)pid, name, sizeof name) != 0)
            continue;
        buf_printf(j, "%s{\"pid\":%ld,\"name\":", first ? "" : ",", pid);
        buf_json_str(j, name);
        proc_details((int)pid, &ppid, &lens);
        buf_printf(j, ",\"ppid\":%d,\"lens\":%s,\"registered\":%s,\"watched\":%s}",
                   (int)ppid, lens < 0 ? "null" : lens ? "true" : "false",
                   registered((int)pid) ? "true" : "false",
                   watched_by_table((int)pid, name) ? "true" : "false");
        first = 0;
    }
    if (d)
        closedir(d);
    buf_printf(j, "]");
}

static void reply_watches(struct buf *j)
{
    int first = 1;

    buf_printf(j, ",\"watches\":[");
    for (int i = 0; i < PSC_MAX_WATCH; i++) {
        const struct psc_watch *w = &D.ctl->watch[i];
        if (w->kind == PSC_MATCH_NONE)
            continue;
        buf_printf(j, "%s{\"match\":", first ? "" : ",");
        if (w->kind == PSC_MATCH_PID) {
            buf_printf(j, "\"pid\",\"value\":%d", (int)w->pid);
        } else {
            buf_printf(j, "\"name\",\"value\":");
            buf_json_str(j, w->name);
        }
        buf_printf(j, ",\"failures_only\":%s,\"ring_kb\":%u}",
                   (w->flags & PSC_WF_FAILURES_ONLY) ? "true" : "false", w->ring_kb);
        first = 0;
    }
    buf_printf(j, "]");
}

/* Parse "match"/"value" of a watch or unwatch command. */
static int parse_target(const char *cmd, uint32_t *kind, int32_t *pid, char *name)
{
    char match[16];
    long long v;

    if (json_get_str(cmd, "match", match, sizeof match) != 0)
        return -1;
    if (strcmp(match, "pid") == 0) {
        if (json_get_int(cmd, "value", &v) != 0 || v <= 0)
            return -1;
        *kind = PSC_MATCH_PID;
        *pid = (int32_t)v;
        name[0] = '\0';
        return 0;
    }
    if (strcmp(match, "name") == 0) {
        if (json_get_str(cmd, "value", name, PSC_NAME_MAX) != 0 || !name[0])
            return -1;
        *kind = PSC_MATCH_NAME;
        *pid = 0;
        return 0;
    }
    return -1;
}

static void handle_command(const char *cmd)
{
    struct buf j = {0};
    char op[32], name[PSC_NAME_MAX];
    long long id = 0;
    uint32_t kind;
    int32_t pid;
    const char *error = NULL;

    json_get_int(cmd, "id", &id);
    buf_printf(&j, "{\"id\":%lld", id);

    if (json_get_str(cmd, "cmd", op, sizeof op) != 0) {
        error = "missing cmd";
    } else if (strcmp(op, "watch") == 0) {
        int fo = 0;
        long long kb = 0;
        json_get_bool(cmd, "failures_only", &fo);
        json_get_int(cmd, "ring_kb", &kb);
        if (parse_target(cmd, &kind, &pid, name) != 0)
            error = "watch needs match (pid or name) and value";
        else if (set_watch(kind, pid, name, fo, (uint32_t)(kb > 0 ? kb : 0)) != 0)
            error = "watch table full";
        else
            logv("watch %s %s%s", kind == PSC_MATCH_PID ? "pid" : "name",
                 kind == PSC_MATCH_PID ? "" : name, fo ? " (failures only)" : "");
    } else if (strcmp(op, "unwatch") == 0) {
        if (parse_target(cmd, &kind, &pid, name) != 0)
            error = "unwatch needs match (pid or name) and value";
        else if (clear_watch(kind, pid, name) != 0)
            error = "no such watch";
    } else if (strcmp(op, "unwatch_all") == 0) {
        ctl_begin();
        memset(D.ctl->watch, 0, sizeof D.ctl->watch);
        ctl_end();
    } else if (strcmp(op, "list_processes") == 0) {
        reply_processes(&j);
    } else if (strcmp(op, "list_watches") == 0) {
        reply_watches(&j);
    } else if (strcmp(op, "ping") != 0) {
        error = "unknown cmd";
    }

    if (error) {
        buf_printf(&j, ",\"ok\":false,\"error\":");
        buf_json_str(&j, error);
        buf_printf(&j, "}");
    } else {
        buf_printf(&j, ",\"ok\":true}");
    }
    send_json(PWP_REPLY, &j);
    buf_free(&j);
}

/* ------------------------------------------------------------- network */

static int setup_listen(void)
{
    struct sockaddr_in sa;
    int one = 1, e;

    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)D.port);
    if (inet_pton(AF_INET, D.addr, &sa.sin_addr) != 1) {
        fprintf(stderr, "periscoped: bad address %s\n", D.addr);
        exit(1);
    }
    D.lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (D.lfd < 0)
        return -1;
    setsockopt(D.lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(D.lfd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(D.lfd, 1) != 0) {
        e = errno;
        close(D.lfd);
        D.lfd = -1;
        errno = e;
        return -1;
    }
    fcntl(D.lfd, F_SETFL, fcntl(D.lfd, F_GETFL) | O_NONBLOCK);
    return 0;
}

/*
 * Early in boot the network stack may not run yet: keep tracing and
 * spooling, and try again every second (from the housekeeping step).
 */
static void try_listen(void)
{
    static int warned;

    if (setup_listen() == 0) {
        logv("listening on %s:%d", D.addr, D.port);
    } else if (!warned) {
        fprintf(stderr, "periscoped: cannot listen on %s:%d yet (%s), retrying every second\n",
                D.addr, D.port, strerror(errno));
        warned = 1;
    }
}

/*
 * -b: go to the background once the shared memory and the startup watches
 * are in place, so that a boot script can start the services to trace on
 * the next line. The parent exits only after the child has taken over as
 * the daemon PID that lenses check.
 */
static void background(void)
{
    sigset_t set, old;
    int sig = 0;
    pid_t pid;

    /* Signals, not a pipe: early in boot QNX has no pipe manager yet. */
    sigemptyset(&set);
    sigaddset(&set, SIGUSR1);
    sigaddset(&set, SIGCHLD);
    sigprocmask(SIG_BLOCK, &set, &old);
    pid = fork();
    if (pid < 0)
        die("fork");
    if (pid > 0) {
        sigwait(&set, &sig);
        _exit(sig == SIGUSR1 ? 0 : 1);   /* SIGCHLD: the child died */
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
    setsid();
    D.ctl->daemon_pid = (int32_t)getpid();
    atomic_thread_fence(memory_order_release);
    kill(getppid(), SIGUSR1);
}

static void drop_client(const char *why)
{
    logv("client disconnected (%s)", why);
    close(D.cfd);
    D.cfd = -1;
    D.in.len = 0;
    D.out.len = 0;
    D.strs.sent = 0;
}

static void accept_client(void)
{
    int fd = accept(D.lfd, NULL, NULL);
    int one = 1;

    if (fd < 0)
        return;
    if (D.cfd >= 0) {
        /* One GUI at a time: the newest connection wins. */
        drop_client("replaced by a new connection");
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    flush_pending(); /* into the spool: nothing may precede HELLO */
    D.cfd = fd;
    D.strs.sent = 0;
    logv("client connected");

    send_hello();
    sync_strings();
    if (D.spool_fd >= 0) {
        spool_replay();
    } else {
        buf_append(&D.out, D.spool.data, D.spool.len);
        D.spool.len = 0;
    }
    send_status();
}

static void read_client(void)
{
    uint8_t tmp[16384];
    ssize_t n = read(D.cfd, tmp, sizeof tmp);

    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        drop_client(n == 0 ? "closed" : strerror(errno));
        return;
    }
    if (n < 0)
        return;
    buf_append(&D.in, tmp, (size_t)n);

    while (D.in.len >= PWP_HEADER_SIZE) {
        uint8_t type;
        uint32_t len;
        if (pwp_parse_header(D.in.data, &type, &len) != 0) {
            drop_client("bad frame");
            return;
        }
        if (D.in.len < PWP_HEADER_SIZE + len)
            break;
        if (type == PWP_COMMAND) {
            char *json = malloc(len + 1);
            if (json) {
                memcpy(json, D.in.data + PWP_HEADER_SIZE, len);
                json[len] = '\0';
                handle_command(json);
                free(json);
            }
        }
        /* HELLO and unknown frame types are skipped. */
        buf_consume(&D.in, PWP_HEADER_SIZE + len);
    }
}

static void write_client(void)
{
    while (D.out.len > 0) {
        ssize_t n = write(D.cfd, D.out.data, D.out.len);
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR)
                return;
            drop_client(strerror(errno));
            return;
        }
        buf_consume(&D.out, (size_t)n);
    }
}

/* ---------------------------------------------------------------- main */

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* Embedded with usemsg on QNX, so that `use periscoped` works on the target. */
#ifdef __USAGE
%C - Periscope daemon: serves file-open events from the lens over PWP

%C [-a addr] [-p port] [-k ring_kb] [-s spool_mb] [-f file] [-w name]... [-W name]... [-b] [-v]

Options:
 -a addr     listen address (default 0.0.0.0)
 -p port     listen port (default 7770)
 -k kb       default ring size per watched process (default 128)
 -s mb       events kept while no client is connected (default 8)
 -f file     keep them in this file instead of memory (a capture that
             pwpdump -r and the GUI can read); a previous file is kept
             as file.1
 -w name     watch processes with this name from startup
 -W name     same, failures only
 -b          go to the background once ready to trace (for boot scripts:
             the next command already runs with the daemon in place)
 -v          log to stderr

If the network is not up yet, it traces anyway and starts listening as soon
as it can. Start it before the processes to trace, and load the lens in them with
LD_PRELOAD=/lib/libperiscope.so. Clients: the Periscope GUI, or pwpdump.
#endif

static void usage(void)
{
    fprintf(stderr,
        "usage: periscoped [-a addr] [-p port] [-k ring_kb] [-s spool_mb] [-f file]\n"
        "                  [-w name]... [-W name]... [-b] [-v]\n"
        "  -a addr     listen address (default 0.0.0.0)\n"
        "  -p port     listen port (default %d)\n"
        "  -k kb       default ring size per watched process (default %u)\n"
        "  -s mb       events kept while no GUI is connected (default 8)\n"
        "  -f file     keep them in this file instead of memory\n"
        "  -w name     watch processes with this name from startup\n"
        "  -W name     same, failures only\n"
        "  -b          go to the background once ready to trace\n"
        "  -v          log to stderr\n",
        PWP_DEFAULT_PORT, PSC_RING_DEFAULT_KB);
    exit(2);
}

int main(int argc, char **argv)
{
    int opt;
    uint64_t next_housekeep;

    D.addr = "0.0.0.0";
    D.port = PWP_DEFAULT_PORT;
    D.spool_max = 8u * 1024u * 1024u;
    D.ring_kb = PSC_RING_DEFAULT_KB;
    D.cfd = -1;
    D.spool_fd = -1;
    strtab_init(&D.strs);

    while ((opt = getopt(argc, argv, "a:p:k:s:f:w:W:vbh")) != -1) {
        switch (opt) {
        case 'a': D.addr = optarg; break;
        case 'p': D.port = atoi(optarg); break;
        case 'k': D.ring_kb = (uint32_t)atoi(optarg); break;
        case 's': D.spool_max = (size_t)atoi(optarg) * 1024u * 1024u; break;
        case 'f': D.spool_path = optarg; break;
        case 'w':
        case 'W':
            if (D.npresets < MAX_PRESETS) {
                struct preset *p = &D.presets[D.npresets++];
                snprintf(p->name, sizeof p->name, "%s", optarg);
                p->failures_only = opt == 'W';
            }
            break;
        case 'v': D.verbose = 1; break;
        case 'b': D.background = 1; break;
        default:  usage();
        }
    }
    if (D.port <= 0 || D.port > 65535)
        usage();

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    clock_setup();
    if (D.spool_path)
        spool_open();
    setup_shm();
    for (int i = 0; i < D.npresets; i++)
        set_watch(PSC_MATCH_NAME, 0, D.presets[i].name, D.presets[i].failures_only, 0);
    D.lfd = -1;
    try_listen();
    if (D.background)
        background();

    next_housekeep = mono_ns() + HOUSEKEEP_NS;
    while (!g_stop) {
        struct pollfd pfd[2];
        int n = 0;

        pfd[n].fd = D.lfd;
        pfd[n].events = POLLIN;
        n++;
        if (D.cfd >= 0) {
            pfd[n].fd = D.cfd;
            pfd[n].events = POLLIN | (D.out.len ? POLLOUT : 0);
            n++;
        }
        if (poll(pfd, (nfds_t)n, DRAIN_INTERVAL_MS) < 0 && errno != EINTR)
            die("poll");

        if (pfd[0].revents & POLLIN)
            accept_client();
        if (n > 1 && D.cfd >= 0 && (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)))
            read_client();

        drain_all();
        if (mono_ns() >= next_housekeep) {
            if (D.lfd < 0)
                try_listen();
            reap();
            send_status();
            next_housekeep = mono_ns() + HOUSEKEEP_NS;
        }
        if (D.cfd >= 0 && D.out.len)
            write_client();
        if (D.cfd >= 0 && D.out.len > MAX_OUTBUF)
            drop_client("client too slow");
    }

    logv("stopping");
    teardown_shm();
    if (D.cfd >= 0)
        close(D.cfd);
    close(D.lfd);
    if (D.spool_fd >= 0)
        close(D.spool_fd);
    buf_free(&D.in);
    buf_free(&D.out);
    buf_free(&D.pending);
    buf_free(&D.spool);
    strtab_free(&D.strs);
    return 0;
}
