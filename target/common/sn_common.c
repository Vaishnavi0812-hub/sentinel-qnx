/*
 * sn_common.c - small QNX helpers shared by every Sentinel process.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include "sentinel.h"

uint64_t sn_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Run the calling thread FIFO at prio. Threads created afterwards inherit it. */
int sn_set_prio(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != EOK) fprintf(stderr, "sentinel: cannot set priority %d: %s\n", prio, strerror(rc));
    return rc;
}

void *sn_map_shm(const char *name, unsigned size, int create)
{
    int fd = shm_open(name, create ? (O_RDWR | O_CREAT) : O_RDWR, 0600);
    if (fd == -1) return NULL;
    if (create && ftruncate(fd, size) == -1) { close(fd); return NULL; }
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

int sl_read(const sn_seq_t *s, void *dst, const void *src, unsigned len)
{
    for (int tries = 0; tries < 2000; tries++) {
        uint32_t a = atomic_load_explicit(&((sn_seq_t *)s)->v, memory_order_acquire);
        if (a & 1u) { sched_yield(); continue; }
        memcpy(dst, src, len);
        atomic_thread_fence(memory_order_acquire);
        uint32_t b = atomic_load_explicit(&((sn_seq_t *)s)->v, memory_order_relaxed);
        if (a == b) return 0;
    }
    memcpy(dst, src, len);   /* writer died mid-update: best effort */
    return -1;
}

const char *sn_ctrl_state_name(uint32_t s)
{
    static const char *n[] = { "IDLE", "NORMAL", "DEGRADED", "SAFE_STOP" };
    return s < 4 ? n[s] : "?";
}

const char *sn_sensor_health_name(uint32_t s)
{
    static const char *n[] = { "OK", "TIMEOUT", "DEAD", "IMPLAUSIBLE", "STUCK", "SPIKE" };
    return s < 6 ? n[s] : "?";
}

const char *sn_proc_state_name(uint32_t s)
{
    static const char *n[] = { "down", "starting", "up", "restarting", "failed", "rebooting" };
    return s < 6 ? n[s] : "?";
}

const char *sn_proc_name(uint32_t id)
{
    static const char *n[] = { "pumpd", "flowsensord", "controller", "monolith" };
    return id < P_COUNT ? n[id] : "?";
}
