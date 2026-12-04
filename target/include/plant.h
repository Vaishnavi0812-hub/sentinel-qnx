/*
 * plant.h - simulated infusion line ("the physical world").
 *
 * Deliberately free of QNX headers so the physics can be unit-tested on any
 * host (see tests/test_plant.c).
 *
 * Model: motor duty u (0..1) drives a fluid line whose steady-state flow is
 *   u * SN_FLOW_MAX_MLH * efficiency(t)
 * where efficiency varies stepwise every 4 s (back-pressure / syringe
 * friction). Flow follows a first-order response with time constant tau.
 * A hardware watchdog in the motor controller stops the motor if the driver
 * has not refreshed the command for SN_HW_WDT_NS - exactly what a real pump
 * motor controller does, and what makes a dead driver dangerous only for a
 * bounded time.
 *
 * Everything is evaluated analytically between breakpoints, so the delivered
 * volume is exact regardless of how often anyone samples it.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef SENTINEL_PLANT_H
#define SENTINEL_PLANT_H

#include <stdint.h>

#define SN_FLOW_MAX_MLH   500.0          /* motor at 100 % duty            */
#define SN_PLANT_TAU_S      0.30         /* first-order flow response      */
#define SN_EFF_BUCKET_NS  4000000000ULL  /* back-pressure changes every 4 s */
#define SN_EFF_MIN          0.82
#define SN_EFF_SPAN         0.22
#define SN_EFF_NOMINAL      (SN_EFF_MIN + SN_EFF_SPAN / 2.0)
#define SN_HW_WDT_NS      500000000ULL   /* motor hardware watchdog        */

typedef struct {
    double   u;           /* motor duty applied since t0, 0..1           */
    double   f0;          /* true flow at t0, mL/h                       */
    double   vol0;        /* true delivered volume at t0, mL             */
    uint64_t t0_ns;       /* CLOCK_MONOTONIC                             */
    uint64_t last_cmd_ns; /* last watchdog kick from the driver          */
    uint64_t cmd_count;
} sn_world_data_t;

/* Line efficiency at time t (deterministic, piecewise constant). */
double plant_efficiency(uint64_t t_ns);

/* True flow and cumulative delivered volume at now_ns. now_ns < t0 is
 * treated as t0. */
void plant_eval(const sn_world_data_t *w, uint64_t now_ns,
                double *flow_mlh, double *vol_ml);

/* Apply a new motor command at now_ns (also kicks the hardware watchdog).
 * u is clamped to [0,1]; NaN is treated as 0. */
void plant_command(sn_world_data_t *w, uint64_t now_ns, double u);

/* Reset the world to "motor stopped, nothing delivered". */
void plant_reset(sn_world_data_t *w, uint64_t now_ns);

#endif
