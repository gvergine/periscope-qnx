/*
 * Test program for the end-to-end test: opens files in every way the lens
 * wraps, some successfully and some not.
 *
 *   opener <dir> <rounds> <pause_ms>
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <share.h>
#endif

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "/tmp";
    int rounds = argc > 2 ? atoi(argv[2]) : 1;
    int pause_ms = argc > 3 ? atoi(argv[3]) : 0;
    char path[512];

    for (int r = 0; r < rounds; r++) {
        int fd;
        FILE *f;
        DIR *d;

        snprintf(path, sizeof path, "%s/periscope-present.txt", dir);
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);   /* succeeds */
        if (fd >= 0) close(fd);

        fd = open("/periscope/does/not/exist", O_RDONLY);       /* ENOENT */
        if (fd >= 0) close(fd);

        fd = open(dir, O_WRONLY);                               /* EISDIR */
        if (fd >= 0) close(fd);

        fd = openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC);      /* succeeds */
        if (fd >= 0) close(fd);

        f = fopen(path, "r");                                   /* succeeds */
        if (f) fclose(f);

        f = fopen("/periscope/missing.conf", "r");              /* ENOENT */
        if (f) fclose(f);

        d = opendir(dir);                                       /* succeeds */
        if (d) closedir(d);

        snprintf(path, sizeof path, "%s/periscope-creat.txt", dir);
        fd = creat(path, 0600);                                 /* succeeds */
        if (fd >= 0) close(fd);

#ifdef __QNXNTO__
        fd = sopen(path, O_RDONLY, SH_DENYNO);                  /* succeeds */
        if (fd >= 0) close(fd);

        fd = open_ext("/periscope/ext/missing", O_RDONLY, 0, 0); /* ENOENT */
        if (fd >= 0) close(fd);

        /* Opens made inside libc: getpwnam() reads /etc/passwd, mkstemp()
         * creates a file. On QNX both go through the wrapped functions. */
        getpwnam("root");
        snprintf(path, sizeof path, "%s/periscope-tmp.XXXXXX", dir);
        fd = mkstemp(path);
        if (fd >= 0) { close(fd); unlink(path); }
#endif

        if (r == 0) {
            /* A forked child must get its own ring, not write into ours. */
            pid_t pid = fork();
            if (pid == 0) {
                fd = open("/periscope/from/child", O_RDONLY);
                _exit(fd >= 0 ? 1 : 0);
            }
            if (pid > 0)
                waitpid(pid, NULL, 0);
        }

        if (pause_ms > 0) {
            struct timespec ts = { pause_ms / 1000, (long)(pause_ms % 1000) * 1000000L };
            nanosleep(&ts, NULL);
        }
    }
    return 0;
}
