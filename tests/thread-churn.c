// SPDX-License-Identifier: GPL-2.0
/*
 * Threads that spawn and exit quickly, for <seconds>, to make a thread
 * disappear between perf-prof's -p thread scan and perf_evlist__open().
 * The open then fails with -ESRCH and prof_dev_open_internal() reinits.
 *
 * Prints "WORKLOAD <pid>" so the test can pass the pid to perf-prof -p.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *short_worker(void *arg)
{
    usleep(1000);
    return NULL;
}

static void *spawner(void *arg)
{
    double end = *(double *)arg;

    while (now() < end) {
        pthread_t t;
        if (pthread_create(&t, NULL, short_worker, NULL) == 0)
            pthread_detach(t);
        usleep(100);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    double seconds = argc > 1 ? atof(argv[1]) : 1.0;
    double end = now() + seconds;
    pthread_t t;
    int i;

    setbuf(stdout, NULL);
    printf("WORKLOAD %d\n", getpid());
    for (i = 0; i < 8; i++) {
        assert(pthread_create(&t, NULL, spawner, &end) == 0);
        pthread_detach(t);
    }
    while (now() < end + 0.1)
        usleep(10000);
    for (;;)
        pause();
}
