/*
 * sim.c - see sim.h.
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include "sim.h"

static double urand(sensor_sim_t *s)
{
    s->rng = s->rng * 1664525u + 1013904223u;
    return ((s->rng >> 8) + 0.5) / 16777216.0;
}

static double gauss(sensor_sim_t *s)
{
    return sqrt(-2.0 * log(urand(s))) * cos(6.283185307179586 * urand(s));
}

void sensor_sim_init(sensor_sim_t *s, uint32_t seed)
{
    s->fault = SF_NONE;
    s->seq = 0;
    s->rng = seed ? seed : 1;
    s->stuck_val = 0.0;
    s->last_val = 0.0;
}

void sensor_sim_sample(sensor_sim_t *s, const sn_world_t *world, sn_flow_sample_t *out)
{
    sn_world_data_t w;
    uint64_t now = sn_now_ns();
    sl_read(&world->seq, &w, &world->d, sizeof(w));
    double f;
    plant_eval(&w, now, &f, NULL);

    /* 1.5 mL/h RMS noise, 0.1 mL/h ADC resolution */
    double v = round((f + 1.5 * gauss(s)) * 10.0) / 10.0;

    switch (s->fault) {
    case SF_STUCK:
        v = s->stuck_val;                /* front end latched */
        break;
    case SF_NOISE:                       /* EMI: 6 % of samples spike */
        if (urand(s) < 0.06) v += (urand(s) < 0.5 ? -1.0 : 1.0) * (200.0 + 200.0 * urand(s));
        break;
    default:
        s->stuck_val = v;
        break;
    }
    s->last_val = v;
    out->mlh = v;
    out->t_ns = now;
    out->seq = ++s->seq;
    out->flags = s->fault;
}

void sensor_sim_misbehave(uint32_t fault)
{
    if (fault == SF_CRASH) {
        fprintf(stderr, "flow sensor: injected fault - dereferencing NULL\n");
        volatile int *p = NULL;
        *p = 0xDEAD;                     /* real SIGSEGV */
    } else if (fault == SF_HANG) {
        fprintf(stderr, "flow sensor: injected fault - hanging forever\n");
        for (;;) pause();
    }
}

void pump_hw_write(sn_world_t *world, double u)
{
    uint64_t now = sn_now_ns();
    sl_write_begin(&world->seq);
    plant_command(&world->d, now, u);
    sl_write_end(&world->seq);
}

sn_world_t *sn_world_attach(void)
{
    sn_world_t *w = sn_map_shm(SN_SHM_WORLD, sizeof(sn_world_t), 0);
    if (!w || w->magic != SN_MAGIC || w->version != SN_VERSION) {
        fprintf(stderr, "sentinel: world shared memory missing - start the supervisor first\n");
        return NULL;
    }
    return w;
}

sn_status_t *sn_status_attach(void)
{
    sn_status_t *s = sn_map_shm(SN_SHM_STATUS, sizeof(sn_status_t), 0);
    if (!s || s->magic != SN_MAGIC || s->version != SN_VERSION) {
        fprintf(stderr, "sentinel: status shared memory missing - start the supervisor first\n");
        return NULL;
    }
    return s;
}

void sn_notify_supervisor(int code, int value)
{
    static int coid = -1;
    if (coid == -1) coid = name_open(SN_SUP_NAME, 0);
    if (coid == -1) return;
    if (MsgSendPulse(coid, -1, code, value) == -1) {
        name_close(coid);                /* supervisor restarted: reconnect next time */
        coid = -1;
    }
}
