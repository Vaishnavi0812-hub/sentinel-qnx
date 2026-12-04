/*
 * drivers.h - the flow-sensor and pump-motor drivers as reusable modules.
 *
 * In the isolated architecture each runs alone in its own process
 * (flowsensord, pumpd). In the monolithic contrast build both live inside
 * one process together with the control loop - same code, different
 * fault containment.
 * SPDX-License-Identifier: MIT
 */
#ifndef SENTINEL_DRIVERS_H
#define SENTINEL_DRIVERS_H

#include <pthread.h>
#include "rm.h"
#include "sim.h"

/* lock may be NULL (single-threaded driver process). */
void flow_driver_init(sn_world_t *w, sn_status_t *st, int fixed_priority, pthread_mutex_t *lock);
void flow_driver_attach(dispatch_t *dpp);
/* Take a sample exactly as the hardware path would (hangs if a HANG fault
 * is active, crashes if CRASH). */
void flow_driver_sample(sn_flow_sample_t *out);

void pump_driver_init(sn_world_t *w, sn_status_t *st, pthread_mutex_t *lock);
void pump_driver_attach(dispatch_t *dpp);
double pump_driver_set(double u);
void pump_driver_safe(void);

#endif
