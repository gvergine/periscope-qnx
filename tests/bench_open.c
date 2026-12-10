/*
 * Cost of an open() call, to measure what the lens adds (tools/vm/vm.sh bench).
 *
 *   bench_open [calls] [rounds]
 *
 * Times `calls` failing opens of a path that does not exist, `rounds` times,
 * and prints the fastest round in ns per call: the fastest is the one least
 * disturbed by the rest of the system.
 *
 * Copyright 2026 Giovanni Vergine
 * SPDX-License-Identifier: Apache-2.0
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

int main(int argc, char **argv)
{
    long calls = argc > 1 ? atol(argv[1]) : 100000;
    int rounds = argc > 2 ? atoi(argv[2]) : 5;
    double best = 0;

    for (int r = 0; r < rounds; r++) {
        double t0 = now_ns();
        for (long i = 0; i < calls; i++) {
            int fd = open("/periscope-bench/missing", O_RDONLY);
            if (fd >= 0)
                close(fd);
        }
        double per = (now_ns() - t0) / calls;
        if (r == 0 || per < best)
            best = per;
    }
    printf("%.0f\n", best);
    return 0;
}
