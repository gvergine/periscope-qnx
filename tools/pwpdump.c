/*
 * pwpdump: connect to periscoped and print events, strace style.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 *
 * Runs on the target or on any POSIX host. Examples:
 *   pwpdump -h 10.0.2.15 -w myservice -F
 *   pwpdump -r /data/boot.pscap          (a capture or periscoped -f spool)
 */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "pwp/pwp.h"

static char   **g_strs;
static uint32_t g_nstrs;
static long     g_events;
static int      g_verbose;
static volatile sig_atomic_t g_stop;

static const char *str(uint32_t id)
{
    return id && id < g_nstrs && g_strs[id] ? g_strs[id] : "";
}

static int send_frame(int fd, uint8_t type, const char *json)
{
    uint8_t hdr[PWP_HEADER_SIZE];
    size_t len = strlen(json);

    pwp_put_header(hdr, type, (uint32_t)len);
    if (write(fd, hdr, sizeof hdr) != (ssize_t)sizeof hdr ||
        write(fd, json, len) != (ssize_t)len)
        return -1;
    return 0;
}

static void flags_str(uint32_t f, char *out, size_t n)
{
    static const struct { uint32_t bit; const char *name; } names[] = {
        { PWP_O_CREAT, "O_CREAT" }, { PWP_O_EXCL, "O_EXCL" },
        { PWP_O_TRUNC, "O_TRUNC" }, { PWP_O_APPEND, "O_APPEND" },
        { PWP_O_NONBLOCK, "O_NONBLOCK" }, { PWP_O_DIRECTORY, "O_DIRECTORY" },
        { PWP_O_CLOEXEC, "O_CLOEXEC" }, { PWP_O_NOFOLLOW, "O_NOFOLLOW" },
        { PWP_O_SYNC, "O_SYNC" },
    };
    const char *acc = (f & PWP_O_ACCMODE) == PWP_O_WRONLY ? "O_WRONLY" :
                      (f & PWP_O_ACCMODE) == PWP_O_RDWR ? "O_RDWR" : "O_RDONLY";
    snprintf(out, n, "%s", acc);
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (f & names[i].bit) {
            strncat(out, "|", n - strlen(out) - 1);
            strncat(out, names[i].name, n - strlen(out) - 1);
        }
}

static void on_strings(const uint8_t *p, uint32_t len)
{
    uint32_t count, off = 4;

    if (len < 4)
        return;
    count = pwp_get_u32(p);
    for (uint32_t i = 0; i < count && off + 6 <= len; i++) {
        uint32_t id = pwp_get_u32(p + off);
        uint16_t sl = pwp_get_u16(p + off + 4);
        off += 6;
        if (off + sl > len)
            return;
        if (id >= g_nstrs) {
            uint32_t n = g_nstrs ? g_nstrs : 1024;
            while (n <= id)
                n *= 2;
            char **s = realloc(g_strs, n * sizeof *s);
            if (!s)
                exit(1);
            memset(s + g_nstrs, 0, (n - g_nstrs) * sizeof *s);
            g_strs = s;
            g_nstrs = n;
        }
        free(g_strs[id]);
        g_strs[id] = strndup((const char *)p + off, sl);
        off += sl;
    }
}

static void on_events(const uint8_t *p, uint32_t len, long max)
{
    uint32_t count;
    uint16_t rsize;

    if (len < PWP_EVENTS_HEADER)
        return;
    count = pwp_get_u32(p);
    rsize = pwp_get_u16(p + 4);
    if (rsize < PWP_EVENT_V1_SIZE)
        return;
    for (uint32_t i = 0; i < count; i++) {
        size_t off = PWP_EVENTS_HEADER + (size_t)i * rsize;
        struct pwp_event e;
        char fl[160], tbuf[32];
        struct tm tm;
        time_t secs;

        if (off + rsize > len)
            return;
        pwp_get_event(p + off, rsize, &e);
        secs = (time_t)(e.t_ns / 1000000000ll);
        localtime_r(&secs, &tm);
        strftime(tbuf, sizeof tbuf, "%H:%M:%S", &tm);
        flags_str(e.flags, fl, sizeof fl);

        printf("%s.%06ld %s[%d/%d] %s(\"%s\", %s) = %d",
               tbuf, (long)((e.t_ns % 1000000000ll) / 1000),
               str(e.name_id), e.pid, e.tid, pwp_call_name(e.call),
               str(e.path_id), fl, e.result);
        if (e.result < 0)
            printf(" %s (%d)", e.err_name_id ? str(e.err_name_id) : "errno", e.err);
        if (g_verbose && e.ppid)
            printf(" [ppid %d]", e.ppid);
        putchar('\n');
        g_events++;
        if (max > 0 && g_events >= max) {
            g_stop = 1;
            return;
        }
    }
    fflush(stdout);
}

/* -t needs sub-second precision: time() would end `-t 1` after 1 ms at worst. */
static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int connect_to(const char *host, const char *port)
{
    struct addrinfo hints, *res, *ai;
    int fd = -1;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0)
        return -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int contains(const uint8_t *p, uint32_t len, const char *needle)
{
    size_t n = strlen(needle);
    for (uint32_t i = 0; i + n <= len; i++)
        if (memcmp(p + i, needle, n) == 0)
            return 1;
    return 0;
}

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* Embedded with usemsg on QNX, so that `use pwpdump` works on the target. */
#ifdef __USAGE
%C - print Periscope file-open events from periscoped, strace style

%C [-h host] [-p port] [-w name] [-W name] [-P pid] [-F] [-l] [-n count] [-t seconds] [-v]
%C -r file [-n count] [-v]

Options:
 -h host   daemon address (default 127.0.0.1)
 -p port   daemon port (default 7770)
 -w name   watch processes with this name (repeatable)
 -P pid    watch one process ID (repeatable)
 -W name   watch this name, failures only
 -F        failures only for the -w and -P watches
 -l        list processes and exit
 -n count  exit after this many events
 -t secs   exit after this many seconds
 -v        also print HELLO, REPLY and STATUS frames, and parent PIDs
 -r file   print a capture file (.pscap, or a periscoped -f spool) and exit
#endif

static void usage(void)
{
    fprintf(stderr,
        "usage: pwpdump [-h host] [-p port] [-w name] [-W name] [-P pid] [-F]\n"
        "               [-l] [-n count] [-t seconds] [-v]\n"
        "       pwpdump -r file [-n count] [-v]\n"
        "  -w name   watch processes with this name (repeatable)\n"
        "  -P pid    watch one process ID (repeatable)\n"
        "  -W name   watch this name, failures only\n"
        "  -F        failures only for the -w and -P watches\n"
        "  -l        list processes and exit\n"
        "  -n count  exit after this many events\n"
        "  -t secs   exit after this many seconds\n"
        "  -v        also print HELLO, REPLY and STATUS frames, and parent PIDs\n"
        "  -r file   print a capture file (.pscap, or a periscoped -f spool)\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *host = "127.0.0.1", *port = "7770", *capture = NULL;
    const char *watch_names[32], *watch_pids[32], *fail_names[32];
    int nw = 0, np = 0, nf = 0, list = 0, fo = 0, opt, fd, cmd_id = 1;
    long max = 0, secs = 0;
    uint8_t *buf = NULL;
    size_t blen = 0, bcap = 0;
    uint64_t deadline;
    char json[512];

    while ((opt = getopt(argc, argv, "h:p:w:W:P:Fln:t:vr:")) != -1) {
        switch (opt) {
        case 'h': host = optarg; break;
        case 'p': port = optarg; break;
        case 'w': if (nw < 32) watch_names[nw++] = optarg; break;
        case 'W': if (nf < 32) fail_names[nf++] = optarg; break;
        case 'P': if (np < 32) watch_pids[np++] = optarg; break;
        case 'F': fo = 1; break;
        case 'l': list = 1; break;
        case 'n': max = atol(optarg); break;
        case 't': secs = atol(optarg); break;
        case 'v': g_verbose = 1; break;
        case 'r': capture = optarg; break;
        default:  usage();
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    if (capture) {
        char magic[PWP_CAPTURE_MAGIC_LEN];
        fd = open(capture, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "pwpdump: %s: %s\n", capture, strerror(errno));
            return 1;
        }
        if (read(fd, magic, sizeof magic) != (ssize_t)sizeof magic ||
            memcmp(magic, PWP_CAPTURE_MAGIC, sizeof magic) != 0) {
            fprintf(stderr, "pwpdump: %s: not a Periscope capture\n", capture);
            return 1;
        }
        nw = nf = np = list = 0; /* nothing to send */
    } else {
        fd = connect_to(host, port);
        if (fd < 0) {
            fprintf(stderr, "pwpdump: cannot connect to %s:%s: %s\n", host, port, strerror(errno));
            return 1;
        }
        send_frame(fd, PWP_HELLO, "{\"proto\":1,\"client\":\"pwpdump\"}");
    }
    if (list) {
        send_frame(fd, PWP_COMMAND, "{\"id\":1,\"cmd\":\"list_processes\"}");
    }
    for (int i = 0; i < nw; i++) {
        snprintf(json, sizeof json,
                 "{\"id\":%d,\"cmd\":\"watch\",\"match\":\"name\",\"value\":\"%s\",\"failures_only\":%s}",
                 ++cmd_id, watch_names[i], fo ? "true" : "false");
        send_frame(fd, PWP_COMMAND, json);
    }
    for (int i = 0; i < nf; i++) {
        snprintf(json, sizeof json,
                 "{\"id\":%d,\"cmd\":\"watch\",\"match\":\"name\",\"value\":\"%s\",\"failures_only\":true}",
                 ++cmd_id, fail_names[i]);
        send_frame(fd, PWP_COMMAND, json);
    }
    for (int i = 0; i < np; i++) {
        snprintf(json, sizeof json,
                 "{\"id\":%d,\"cmd\":\"watch\",\"match\":\"pid\",\"value\":%ld,\"failures_only\":%s}",
                 ++cmd_id, atol(watch_pids[i]), fo ? "true" : "false");
        send_frame(fd, PWP_COMMAND, json);
    }

    deadline = secs > 0 ? mono_ms() + (uint64_t)secs * 1000u : 0;
    while (!g_stop) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 200);

        if (deadline && mono_ms() >= deadline)
            break;
        if (pr < 0 && errno != EINTR)
            break;
        if (pr <= 0)
            continue;
        if (blen + 65536 > bcap) {
            bcap = bcap ? bcap * 2 : 131072;
            buf = realloc(buf, bcap);
            if (!buf)
                return 1;
        }
        ssize_t n = read(fd, buf + blen, bcap - blen);
        if (n <= 0) {
            if (!capture)
                fprintf(stderr, "pwpdump: connection closed\n");
            else if (blen)
                fprintf(stderr, "pwpdump: %s: truncated frame at the end\n", capture);
            break;
        }
        blen += (size_t)n;

        while (blen >= PWP_HEADER_SIZE && !g_stop) {
            uint8_t type;
            uint32_t len;
            if (pwp_parse_header(buf, &type, &len) != 0) {
                fprintf(stderr, "pwpdump: bad frame\n");
                return 1;
            }
            if (blen < PWP_HEADER_SIZE + len)
                break;
            const uint8_t *p = buf + PWP_HEADER_SIZE;
            switch (type) {
            case PWP_STRINGS: on_strings(p, len); break;
            case PWP_EVENTS:  on_events(p, len, max); break;
            case PWP_REPLY:
                if (list && contains(p, len, "\"processes\"")) {
                    printf("%.*s\n", (int)len, (const char *)p);
                    g_stop = 1;
                    break;
                }
                if (contains(p, len, "\"ok\":false"))
                    fprintf(stderr, "pwpdump: %.*s\n", (int)len, (const char *)p);
                else if (g_verbose)
                    fprintf(stderr, "reply: %.*s\n", (int)len, (const char *)p);
                break;
            case PWP_HELLO:
            case PWP_STATUS:
                if (g_verbose)
                    fprintf(stderr, "%s: %.*s\n", type == PWP_HELLO ? "hello" : "status",
                            (int)len, (const char *)p);
                break;
            default:
                break;
            }
            memmove(buf, buf + PWP_HEADER_SIZE + len, blen - PWP_HEADER_SIZE - len);
            blen -= PWP_HEADER_SIZE + len;
        }
    }
    close(fd);
    free(buf);
    for (uint32_t i = 0; i < g_nstrs; i++)
        free(g_strs[i]);
    free(g_strs);
    return 0;
}
