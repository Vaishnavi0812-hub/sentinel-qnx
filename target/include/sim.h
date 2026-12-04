/*
 * sim.h - simulated device hardware shared by the isolated drivers and the
 * monolithic build: the flow-sensor front end (with injectable faults) and
 * the pump motor register (the world shared memory).
 * SPDX-License-Identifier: MIT
 */
#ifndef SENTINEL_SIM_H
#define SENTINEL_SIM_H

#include "sentinel.h"

typedef struct {
    uint32_t fault;       /* enum sn_sensor_fault */
    uint32_t seq;
    uint32_t rng;
    double   stuck_val;
    double   last_val;
} sensor_sim_t;

void sensor_sim_init(sensor_sim_t *s, uint32_t seed);

/* Produce one measurement from the world (true flow + noise), applying the
 * STUCK / NOISE data faults. CRASH and HANG are process behaviours and are
 * performed by sensor_sim_misbehave(). */
void sensor_sim_sample(sensor_sim_t *s, const sn_world_t *world, sn_flow_sample_t *out);

/* Perform a process-level fault: SF_CRASH dereferences NULL (a genuine
 * SIGSEGV, as a buggy driver would); SF_HANG never returns. */
void sensor_sim_misbehave(uint32_t fault);

/* Pump motor register write: seqlock-protected update of the world. */
void pump_hw_write(sn_world_t *world, double u);

/* Map the world, verifying it was initialised by the supervisor. */
sn_world_t  *sn_world_attach(void);
sn_status_t *sn_status_attach(void);

/* Send a pulse to the supervisor if it is running (connection cached). */
void sn_notify_supervisor(int code, int value);

#endif
