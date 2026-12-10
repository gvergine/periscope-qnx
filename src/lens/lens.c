/*
 * libperiscope.so, "the lens": a preload library that records file opens.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 *
 * Load it with LD_PRELOAD, system-wide or for one program. It does nothing
 * until periscoped is running and the GUI watches this process:
 *
 *   - no daemon:      one counter increment per call; every RETRY_CALLS
 *                     calls, if RETRY_NS have passed, try to attach again
 *   - not watched:    one atomic load and compare per call
 *   - watched:        the real call, then one record into this process's ring
 *
 * Wrapped: open, openat, creat, fopen, freopen, opendir; sopen and open_ext
 * on QNX; the *64 variants on Linux. Inside libc, other functions that open
 * files (getpwnam, tzset, mkstemp, ...) call open() or fopen() through the
 * PLT, so they are seen as well.
 *
 * Rules for code that runs inside every process: libc only, no malloc on the
 * hot path, never block, never call an intercepted function from inside the
 * lens (t_in_lens guards that), and fall back to "not loaded" on any error.
 */
#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#include <sys/process.h>
#endif

#include "periscope/layout.h"
#include "pwp/pwp.h"
#include "../common/ring.h"

#define EXPORT __attribute__((visibility("default")))

/* Embedded with usemsg on QNX, so that `use libperiscope.so` works on the target. */
#ifdef __USAGE
%C - Periscope lens: records file opens for periscoped (preload library)

LD_PRELOAD=/lib/libperiscope.so <program>

Load it system-wide (export LD_PRELOAD in the boot script), for one program
or for one subtree of services. It does nothing until periscoped runs and a
client watches the process; then it records open, openat, creat, fopen,
freopen, opendir, sopen and open_ext. Not loaded into setuid programs and
statically linked programs.
#endif

/* Dormant retry policy: every RETRY_CALLS calls, at most once per RETRY_NS. */
#ifndef PSC_RETRY_CALLS
#define PSC_RETRY_CALLS 64u
#endif
#ifndef PSC_RETRY_NS
#define PSC_RETRY_NS (2ull * 1000000000ull)
#endif

#define NO_DIRFD (-100)

enum { ST_UNINIT = 0, ST_DORMANT, ST_ATTACHED };

/* Real libc functions. */
static int   (*real_open)(const char *, int, ...);
static int   (*real_openat)(int, const char *, int, ...);
static int   (*real_creat)(const char *, mode_t);
static FILE *(*real_fopen)(const char *, const char *);
static FILE *(*real_freopen)(const char *, const char *, FILE *);
static DIR  *(*real_opendir)(const char *);
#ifdef __QNXNTO__
static int   (*real_sopen)(const char *, int, int, ...);
static int   (*real_open_ext)(const char *, int, int, int);
#endif
#ifdef __linux__
static int   (*real_open64)(const char *, int, ...);
static int   (*real_openat64)(int, const char *, int, ...);
static FILE *(*real_fopen64)(const char *, const char *);
#endif

/* Lens state, shared by all threads of the process. */
static _Atomic int       g_state;
static atomic_flag       g_lock = ATOMIC_FLAG_INIT;
static struct psc_ctl *_Atomic g_ctl;
static struct psc_reg   *g_reg;
static _Atomic uint64_t  g_seen_gen;
static _Atomic int       g_watched;
static _Atomic int       g_fail_only;
static struct psc_ring_hdr *_Atomic g_ring;
static size_t            g_ring_size;
static int               g_reg_slot = -1;
static _Atomic uint32_t  g_dormant_calls;
static uint64_t          g_last_try_ns;
static int32_t           g_pid;
static char              g_name[PSC_NAME_MAX];

static __thread int      t_in_lens;

/* ------------------------------------------------------------- utilities */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*
 * Event timestamp in the target's raw clock: ClockCycles() on QNX, about
 * half the cost of clock_gettime(); the daemon converts it to wall time.
 */
static inline uint64_t now_raw(void)
{
#ifdef __QNXNTO__
    return ClockCycles();
#else
    return now_ns();
#endif
}

static int32_t current_tid(void)
{
#ifdef __QNXNTO__
    return (int32_t)pthread_self();
#elif defined(__linux__)
    return (int32_t)syscall(SYS_gettid);
#else
    return 0;
#endif
}

static int lock_try(void)
{
    return !atomic_flag_test_and_set_explicit(&g_lock, memory_order_acquire);
}

static void lock_release(void)
{
    atomic_flag_clear_explicit(&g_lock, memory_order_release);
}

static void resolve(void)
{
    if (!real_open)     real_open     = dlsym(RTLD_NEXT, "open");
    if (!real_openat)   real_openat   = dlsym(RTLD_NEXT, "openat");
    if (!real_creat)    real_creat    = dlsym(RTLD_NEXT, "creat");
    if (!real_fopen)    real_fopen    = dlsym(RTLD_NEXT, "fopen");
    if (!real_freopen)  real_freopen  = dlsym(RTLD_NEXT, "freopen");
    if (!real_opendir)  real_opendir  = dlsym(RTLD_NEXT, "opendir");
#ifdef __QNXNTO__
    if (!real_sopen)    real_sopen    = dlsym(RTLD_NEXT, "sopen");
    if (!real_open_ext) real_open_ext = dlsym(RTLD_NEXT, "open_ext");
#endif
#ifdef __linux__
    if (!real_open64)   real_open64   = dlsym(RTLD_NEXT, "open64");
    if (!real_openat64) real_openat64 = dlsym(RTLD_NEXT, "openat64");
    if (!real_fopen64)  real_fopen64  = dlsym(RTLD_NEXT, "fopen64");
#endif
}

/* Base name of this process's executable, read without the wrappers. */
static void read_own_name(void)
{
#ifdef __QNXNTO__
    /*
     * _cmdname() reads the path the kernel put in the auxiliary vector at
     * exec. /proc/self/exefile is mode 0 under secure procfs (mkqnximage's
     * default), so a process that dropped root cannot read its own.
     */
    const char *src = "/proc/self/exefile";
    const char *path = _cmdname(NULL);
#else
    const char *src = "/proc/self/comm";
    const char *path = NULL;
#endif
    char buf[512];
    ssize_t n = -1;
    int fd;

    if (path && path[0]) {
        const char *base = strrchr(path, '/');
        snprintf(g_name, sizeof g_name, "%s", base ? base + 1 : path);
        return;
    }
    if ((fd = real_open ? real_open(src, O_RDONLY) : -1) >= 0) {
        n = read(fd, buf, sizeof buf - 1);
        close(fd);
    }
    if (n <= 0) {
        g_name[0] = '\0';
        return;
    }
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\0'))
        buf[--n] = '\0';
    const char *base = strrchr(buf, '/');
    base = base ? base + 1 : buf;
    strncpy(g_name, base, sizeof g_name - 1);
    g_name[sizeof g_name - 1] = '\0';
}

static uint32_t map_oflags(int f)
{
    uint32_t r;
    switch (f & O_ACCMODE) {
    case O_WRONLY: r = PWP_O_WRONLY; break;
    case O_RDWR:   r = PWP_O_RDWR; break;
    default:       r = PWP_O_RDONLY; break;
    }
    if (f & O_CREAT)    r |= PWP_O_CREAT;
    if (f & O_EXCL)     r |= PWP_O_EXCL;
    if (f & O_TRUNC)    r |= PWP_O_TRUNC;
    if (f & O_APPEND)   r |= PWP_O_APPEND;
    if (f & O_NONBLOCK) r |= PWP_O_NONBLOCK;
#ifdef O_DIRECTORY
    if (f & O_DIRECTORY) r |= PWP_O_DIRECTORY;
#endif
#ifdef O_CLOEXEC
    if (f & O_CLOEXEC)  r |= PWP_O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    if (f & O_NOFOLLOW) r |= PWP_O_NOFOLLOW;
#endif
#ifdef O_SYNC
    if ((f & O_SYNC) == O_SYNC) r |= PWP_O_SYNC;
#endif
    return r;
}

/* fopen-style mode string to portable flags. */
static uint32_t map_fmode(const char *m)
{
    uint32_t r = PWP_O_RDONLY;
    int plus = m && strchr(m, '+') != NULL;

    if (!m)
        return r;
    switch (m[0]) {
    case 'w': r = (plus ? PWP_O_RDWR : PWP_O_WRONLY) | PWP_O_CREAT | PWP_O_TRUNC; break;
    case 'a': r = (plus ? PWP_O_RDWR : PWP_O_WRONLY) | PWP_O_CREAT | PWP_O_APPEND; break;
    default:  r = plus ? PWP_O_RDWR : PWP_O_RDONLY; break;
    }
    if (strchr(m, 'x')) r |= PWP_O_EXCL;
    if (strchr(m, 'e')) r |= PWP_O_CLOEXEC;
    return r;
}

/* ------------------------------------------------------ attach and watch */

static int daemon_alive(int32_t pid)
{
    return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
}

/*
 * Map the control block and registration table. Called with the lock held.
 * Mappings are published only on success and never unmapped afterwards:
 * another thread may still be reading the old control block, so a daemon
 * restart leaks two small mappings instead of risking a crash.
 */
static int attach(void)
{
    struct stat st;
    struct psc_ctl *ctl;
    struct psc_reg *reg;
    void *p;
    int fd = shm_open(PSC_CTL_NAME, O_RDONLY, 0);

    if (fd < 0)
        return -1;
    if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(struct psc_ctl)) {
        close(fd);
        return -1;
    }
    p = mmap(NULL, sizeof(struct psc_ctl), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return -1;
    ctl = p;
    if (ctl->magic != PSC_CTL_MAGIC || ctl->version != PSC_LAYOUT_VERSION ||
        atomic_load(&ctl->generation) == PSC_GEN_DEAD ||
        !daemon_alive(ctl->daemon_pid)) {
        munmap(ctl, sizeof *ctl);
        return -1;
    }

    fd = shm_open(PSC_REG_NAME, O_RDWR, 0);
    if (fd < 0) {
        munmap(ctl, sizeof *ctl);
        return -1;
    }
    p = mmap(NULL, sizeof(struct psc_reg), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED || ((struct psc_reg *)p)->magic != PSC_REG_MAGIC) {
        if (p != MAP_FAILED)
            munmap(p, sizeof(struct psc_reg));
        munmap(ctl, sizeof *ctl);
        return -1;
    }
    reg = p;

    g_reg = reg;
    g_reg_slot = -1;
    atomic_store(&g_ctl, ctl);
    atomic_store(&g_seen_gen, 0);
    atomic_store(&g_state, ST_ATTACHED);
    return 0;
}

static void try_attach(int force)
{
    uint64_t t;

    if (!lock_try())
        return;
    t = now_ns();
    if (atomic_load(&g_state) == ST_DORMANT &&
        (force || t - g_last_try_ns >= PSC_RETRY_NS)) {
        g_last_try_ns = t;
        t_in_lens = 1;
        attach();
        t_in_lens = 0;
    }
    lock_release();
}

/* Claim a registration slot for this PID. Called with the lock held. */
static int register_pid(void)
{
    if (g_reg_slot >= 0)
        return 0;
    for (int i = 0; i < PSC_REG_SLOTS; i++) {
        int32_t cur = atomic_load_explicit(&g_reg->pid[i], memory_order_relaxed);
        if (cur == g_pid) {
            g_reg_slot = i;
            return 0;
        }
    }
    for (int i = 0; i < PSC_REG_SLOTS; i++) {
        int32_t expected = 0;
        if (atomic_compare_exchange_strong(&g_reg->pid[i], &expected, g_pid)) {
            g_reg_slot = i;
            return 0;
        }
    }
    return -1;
}

/* Create (or recreate) this process's ring. Called with the lock held. */
static int create_ring(struct psc_ctl *ctl, uint32_t kb)
{
    char name[64];
    struct psc_ring_hdr *h;
    struct stat st;
    uint32_t cap;
    size_t total;
    int fd;

    if (kb == 0)
        kb = ctl->default_ring_kb ? ctl->default_ring_kb : PSC_RING_DEFAULT_KB;
    if (kb < PSC_RING_MIN_KB) kb = PSC_RING_MIN_KB;
    if (kb > PSC_RING_MAX_KB) kb = PSC_RING_MAX_KB;
    cap = kb * 1024u;
    total = psc_ring_total_size(cap);

    snprintf(name, sizeof name, PSC_RING_NAME_FMT, (int)g_pid);
    fd = shm_open(name, O_RDWR | O_CREAT, 0666);
    if (fd < 0)
        return -1;
    fchmod(fd, 0666); /* the daemon may run as another user */

    /*
     * A valid ring with our PID already exists when this process exec'd a
     * new program, or re-attaches after a daemon restart. Reuse it as it is:
     * the daemon may have it mapped, and shrinking it would crash the daemon.
     */
    if (fstat(fd, &st) == 0 && (size_t)st.st_size > PSC_RING_DATA_OFFSET) {
        h = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (h != MAP_FAILED) {
            if (psc_ring_check(h, (size_t)st.st_size) == 0 && h->pid == g_pid) {
                close(fd);
                memcpy(h->name, g_name, PSC_NAME_MAX); /* g_name is NUL-terminated */
                h->ppid = (int32_t)getppid();
                g_ring_size = (size_t)st.st_size;
                atomic_store(&g_ring, h);
                return 0;
            }
            munmap(h, (size_t)st.st_size);
        }
    }

    if (ftruncate(fd, 0) != 0 || ftruncate(fd, (off_t)total) != 0) {
        close(fd);
        return -1;
    }
    h = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (h == MAP_FAILED)
        return -1;
    psc_ring_init(h, cap, g_pid, (int32_t)getppid(), g_name);
    g_ring_size = total;
    atomic_store(&g_ring, h);
    return 0;
}

static void detach(void)
{
    atomic_store(&g_watched, 0);
    g_reg_slot = -1;
    g_last_try_ns = now_ns();
    atomic_store(&g_state, ST_DORMANT);
}

/* The generation moved: re-read the watch table. */
static void update(struct psc_ctl *ctl, uint64_t gen)
{
    int watched = 0, fail_only = 0;
    uint32_t ring_kb = 0;

    if (!lock_try())
        return; /* another thread is updating */
    t_in_lens = 1;

    if (gen == PSC_GEN_DEAD) {
        detach();
        goto out;
    }
    if (gen & 1u)
        goto out; /* daemon mid-update; retry on a later call */

    for (int i = 0; i < PSC_MAX_WATCH; i++) {
        const struct psc_watch *w = &ctl->watch[i];
        int match = 0;

        if (w->kind == PSC_MATCH_PID)
            match = w->pid == g_pid;
        else if (w->kind == PSC_MATCH_NAME)
            match = g_name[0] && strncmp(w->name, g_name, PSC_NAME_MAX) == 0;
        if (match && (w->call_mask & PSC_FAMILY_OPEN)) {
            watched = 1;
            fail_only = (w->flags & PSC_WF_FAILURES_ONLY) != 0;
            ring_kb = w->ring_kb;
            break;
        }
    }
    atomic_thread_fence(memory_order_acquire);
    if (atomic_load_explicit(&ctl->generation, memory_order_relaxed) != gen)
        goto out; /* changed while copying; retry on a later call */
    if (ctl->daemon_pid == g_pid)
        watched = 0; /* never trace the daemon itself */

    if (watched) {
        if (!atomic_load(&g_ring) && create_ring(ctl, ring_kb) != 0)
            watched = 0;
        else if (register_pid() != 0)
            watched = 0;
    }
    atomic_store(&g_fail_only, fail_only);
    atomic_store(&g_watched, watched);
    atomic_store(&g_seen_gen, gen);
out:
    t_in_lens = 0;
    lock_release();
}

static void at_fork_child(void)
{
    struct psc_ring_hdr *r = atomic_load(&g_ring);

    atomic_flag_clear(&g_lock);
    if (r)
        munmap(r, g_ring_size);
    atomic_store(&g_ring, NULL);
    atomic_store(&g_watched, 0);
    atomic_store(&g_seen_gen, 0);
    g_reg_slot = -1;
    g_pid = (int32_t)getpid();
}

static void lens_init(void)
{
    if (!lock_try())
        return;
    if (atomic_load(&g_state) == ST_UNINIT) {
        t_in_lens = 1;
        resolve();
        g_pid = (int32_t)getpid();
        read_own_name();
        pthread_atfork(NULL, NULL, at_fork_child);
        atomic_store(&g_state, ST_DORMANT);
        attach();
        g_last_try_ns = now_ns();
        t_in_lens = 0;
    }
    lock_release();
}

__attribute__((constructor))
static void lens_ctor(void)
{
    lens_init();
}

/* Hot path: the ring to record into, or NULL. */
static inline struct psc_ring_hdr *lens_begin(void)
{
    int st;

    if (t_in_lens)
        return NULL;
    st = atomic_load_explicit(&g_state, memory_order_acquire);
    if (st == ST_ATTACHED) {
        struct psc_ctl *ctl = atomic_load_explicit(&g_ctl, memory_order_acquire);
        uint64_t gen = atomic_load_explicit(&ctl->generation, memory_order_acquire);
        if (gen != atomic_load_explicit(&g_seen_gen, memory_order_relaxed))
            update(ctl, gen);
    } else if (st == ST_DORMANT) {
        uint32_t c = atomic_fetch_add_explicit(&g_dormant_calls, 1,
                                               memory_order_relaxed) + 1;
        if (c % PSC_RETRY_CALLS == 0)
            try_attach(0);
    } else {
        lens_init();
    }
    if (!atomic_load_explicit(&g_watched, memory_order_acquire))
        return NULL;
    return atomic_load_explicit(&g_ring, memory_order_acquire);
}

static void record(struct psc_ring_hdr *ring, uint16_t call, const char *path,
                   int result, int err, uint32_t flags, uint32_t mode,
                   int dirfd, uint64_t t)
{
    struct psc_rec_open *r;
    size_t plen;
    uint32_t size;

    if (result >= 0 && atomic_load_explicit(&g_fail_only, memory_order_relaxed))
        return;
    plen = path ? strnlen(path, PSC_PATH_MAX) : 0;
    size = PSC_ALIGN8((uint32_t)(sizeof(struct psc_rec_open) + plen));
    r = (struct psc_rec_open *)psc_ring_reserve(ring, size);
    if (!r)
        return;
    r->t_raw = t;
    r->tid = current_tid();
    r->call = call;
    r->path_len = (uint16_t)plen;
    r->result = result;
    r->err = result < 0 ? err : 0;
    r->flags = flags;
    r->mode = mode;
    r->dirfd = dirfd;
    r->reserved = 0;
    if (plen)
        memcpy(r->path, path, plen);
    psc_ring_commit(&r->rec, size, PSC_REC_OPEN);
}

/* ---------------------------------------------------------------- wrappers */

static inline mode_t take_mode(int oflag, va_list ap)
{
    int need = (oflag & O_CREAT) != 0;
#ifdef O_TMPFILE
    need = need || (oflag & O_TMPFILE) == O_TMPFILE;
#endif
    return need ? (mode_t)va_arg(ap, int) : 0;
}

#define WRAP_OPEN_FD(call_id, realfn, ...)                                    \
    do {                                                                      \
        struct psc_ring_hdr *ring_;                                           \
        uint64_t t_;                                                          \
        int r_, e_;                                                           \
        if (!(realfn)) resolve();                                             \
        if (!(realfn)) { errno = ENOSYS; return -1; }                         \
        ring_ = lens_begin();                                                 \
        if (!ring_) return (realfn)(__VA_ARGS__);                             \
        t_ = now_raw();                                                       \
        t_in_lens = 1;                                                        \
        r_ = (realfn)(__VA_ARGS__);                                           \
        e_ = errno;                                                           \
        t_in_lens = 0;                                                        \
        record(ring_, (call_id), path, r_, e_, map_oflags(oflag), (uint32_t)mode, \
               dirfd_for_record, t_);                                         \
        errno = e_;                                                           \
        return r_;                                                            \
    } while (0)

EXPORT int open(const char *path, int oflag, ...)
{
    va_list ap;
    mode_t mode;
    const int dirfd_for_record = NO_DIRFD;

    va_start(ap, oflag);
    mode = take_mode(oflag, ap);
    va_end(ap);
    WRAP_OPEN_FD(PSC_CALL_OPEN, real_open, path, oflag, mode);
}

EXPORT int openat(int dirfd, const char *path, int oflag, ...)
{
    va_list ap;
    mode_t mode;
    const int dirfd_for_record = dirfd;

    va_start(ap, oflag);
    mode = take_mode(oflag, ap);
    va_end(ap);
    WRAP_OPEN_FD(PSC_CALL_OPENAT, real_openat, dirfd, path, oflag, mode);
}

EXPORT int creat(const char *path, mode_t mode)
{
    const int oflag = O_WRONLY | O_CREAT | O_TRUNC;
    const int dirfd_for_record = NO_DIRFD;

    WRAP_OPEN_FD(PSC_CALL_CREAT, real_creat, path, mode);
}

#ifdef __QNXNTO__
/*
 * QNX entry points that reach the resource manager without going through
 * open(): libc's own fopen() uses sopen(), so a program calling sopen() or
 * open_ext() directly would otherwise be invisible. Inside a wrapped fopen()
 * t_in_lens hides the nested sopen(), so each open is reported once.
 */
EXPORT int sopen(const char *path, int oflag, int share, ...)
{
    va_list ap;
    mode_t mode;
    const int dirfd_for_record = NO_DIRFD;

    va_start(ap, share);
    mode = take_mode(oflag, ap);
    va_end(ap);
    WRAP_OPEN_FD(PSC_CALL_SOPEN, real_sopen, path, oflag, share, mode);
}

EXPORT int open_ext(const char *path, int oflag, int mode, int coflag)
{
    const int dirfd_for_record = NO_DIRFD;

    WRAP_OPEN_FD(PSC_CALL_OPEN_EXT, real_open_ext, path, oflag, mode, coflag);
}
#endif

#ifdef __linux__
EXPORT int open64(const char *path, int oflag, ...)
{
    va_list ap;
    mode_t mode;
    const int dirfd_for_record = NO_DIRFD;

    va_start(ap, oflag);
    mode = take_mode(oflag, ap);
    va_end(ap);
    WRAP_OPEN_FD(PSC_CALL_OPEN, real_open64, path, oflag, mode);
}

EXPORT int openat64(int dirfd, const char *path, int oflag, ...)
{
    va_list ap;
    mode_t mode;
    const int dirfd_for_record = dirfd;

    va_start(ap, oflag);
    mode = take_mode(oflag, ap);
    va_end(ap);
    WRAP_OPEN_FD(PSC_CALL_OPENAT, real_openat64, dirfd, path, oflag, mode);
}
#endif

static FILE *wrap_fopen(FILE *(*fn)(const char *, const char *), uint16_t call,
                        const char *path, const char *fmode)
{
    struct psc_ring_hdr *ring;
    uint64_t t;
    FILE *f;
    int e;

    if (!fn) { errno = ENOSYS; return NULL; }
    ring = lens_begin();
    if (!ring)
        return fn(path, fmode);
    t = now_raw();
    t_in_lens = 1;
    f = fn(path, fmode);
    e = errno;
    t_in_lens = 0;
    record(ring, call, path, f ? 0 : -1, e, map_fmode(fmode), 0666, NO_DIRFD, t);
    errno = e;
    return f;
}

EXPORT FILE *fopen(const char *path, const char *fmode)
{
    if (!real_fopen) resolve();
    return wrap_fopen(real_fopen, PSC_CALL_FOPEN, path, fmode);
}

#ifdef __linux__
EXPORT FILE *fopen64(const char *path, const char *fmode)
{
    if (!real_fopen64) resolve();
    return wrap_fopen(real_fopen64, PSC_CALL_FOPEN, path, fmode);
}
#endif

EXPORT FILE *freopen(const char *path, const char *fmode, FILE *stream)
{
    struct psc_ring_hdr *ring;
    uint64_t t;
    FILE *f;
    int e;

    if (!real_freopen) resolve();
    if (!real_freopen) { errno = ENOSYS; return NULL; }
    ring = path ? lens_begin() : NULL; /* NULL path only changes the mode */
    if (!ring)
        return real_freopen(path, fmode, stream);
    t = now_raw();
    t_in_lens = 1;
    f = real_freopen(path, fmode, stream);
    e = errno;
    t_in_lens = 0;
    record(ring, PSC_CALL_FREOPEN, path, f ? 0 : -1, e, map_fmode(fmode), 0666,
           NO_DIRFD, t);
    errno = e;
    return f;
}

EXPORT DIR *opendir(const char *path)
{
    struct psc_ring_hdr *ring;
    uint64_t t;
    DIR *d;
    int e;

    if (!real_opendir) resolve();
    if (!real_opendir) { errno = ENOSYS; return NULL; }
    ring = lens_begin();
    if (!ring)
        return real_opendir(path);
    t = now_raw();
    t_in_lens = 1;
    d = real_opendir(path);
    e = errno;
    t_in_lens = 0;
    record(ring, PSC_CALL_OPENDIR, path, d ? 0 : -1, e,
           PWP_O_RDONLY | PWP_O_DIRECTORY, 0, NO_DIRFD, t);
    errno = e;
    return d;
}
