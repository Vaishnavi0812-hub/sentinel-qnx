/*
 * hog - best-effort CPU load: one spinning thread per CPU at a given
 * priority, for a bounded time. Simulates a runaway analytics/UI workload.
 *
 *   hog [-p prio] [-t seconds] [-n threads]
 *
 * SPDX-License-Identifier: MIT
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/syspage.h>
#include "sentinel.h"

static volatile uint64_t sink;
static uint64_t end_ns;

static void *spin(void *arg)
{
    (void)arg;
    while (sn_now_ns() < end_ns)
        for (int i = 0; i < 100000; i++) sink += (uint64_t)i;
    return NULL;
}

int main(int argc, char **argv)
{
    int prio = SN_PRIO_HOG_DEFAULT, secs = 15, n = _syspage_ptr->num_cpu, opt;
    while ((opt = getopt(argc, argv, "p:t:n:")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 't': secs = atoi(optarg); break;
        case 'n': n = atoi(optarg); break;
        default: fprintf(stderr, "usage: %s [-p prio] [-t seconds] [-n threads]\n", argv[0]); return 1;
        }
    }
    if (secs < 1 || secs > 600 || n < 1 || n > 64) { fprintf(stderr, "hog: bad arguments\n"); return 1; }
    sn_set_prio(prio);
    end_ns = sn_now_ns() + (uint64_t)secs * 1000000000ULL;
    fprintf(stderr, "hog: %d threads at priority %d for %d s\n", n, prio, secs);
    pthread_t th[64];
    for (int i = 1; i < n; i++) pthread_create(&th[i], NULL, spin, NULL);
    spin(NULL);
    for (int i = 1; i < n; i++) pthread_join(th[i], NULL);
    return 0;
}
