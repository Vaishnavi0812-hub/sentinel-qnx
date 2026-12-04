/*
 * control.h - flow controller: PI loop, sensor plausibility and the
 * NORMAL / DEGRADED / SAFE_STOP safety state machine.
 *
 * Pure logic with no OS calls, shared by the isolated controller process
 * and the monolithic build, and unit-tested on the host (tests/test_control.c).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef SENTINEL_CONTROL_H
#define SENTINEL_CONTROL_H

#include <stdint.h>

enum sn_ctrl_state { CS_IDLE = 0, CS_NORMAL, CS_DEGRADED, CS_SAFE_STOP };
enum sn_sensor_health { SH_OK = 0, SH_TIMEOUT, SH_DEAD, SH_IMPLAUSIBLE, SH_STUCK, SH_SPIKE };

/* How the sensor read went this cycle. */
enum ctl_input { IN_OK = 0, IN_TIMEOUT, IN_DEAD };

#define CTL_KP            0.0007   /* duty per mL/h of error            */
#define CTL_KI            0.0022   /* duty per (mL/h * s)               */
#define CTL_INTEG_LIMIT   0.5
#define CTL_FILTER_ALPHA  0.3
#define CTL_JUMP_MLH      60.0     /* max plausible change per sample   */
#define CTL_RANGE_LO     -10.0
#define CTL_RANGE_HI     650.0
#define CTL_STUCK_N       25       /* identical samples => stuck        */
#define CTL_BAD_N          3       /* consecutive bad => sensor fault   */
#define CTL_RECOVER_N      5       /* consecutive good => recovered     */
#define CTL_RIDE_THROUGH_NS 3000000000ULL /* max open-loop hold before stop */

typedef struct {
    uint32_t state;        /* enum sn_ctrl_state  */
    uint32_t health;       /* enum sn_sensor_health of the latest sample */
    double   setpoint, filt, u, integ;
    int      have_filt, have_last;
    double   last_meas;
    uint32_t bad_run, good_run, same_run;
    uint64_t degraded_since_ns;
    uint64_t rejected;
} ctl_t;

typedef struct {
    int      state_changed;   /* state differs from before the step     */
    int      report_fault;    /* tell the supervisor (once per episode) */
    uint32_t fault_health;
} ctl_out_t;

void ctl_init(ctl_t *c);

/* One control period.
 *   running   therapy active (from the supervisor)
 *   kind/meas result of the sensor read
 *   dt_s      time since the previous step
 * On return c->u is the motor duty to command. */
void ctl_step(ctl_t *c, uint64_t now_ns, int running, double setpoint,
              int kind, double meas, double dt_s, ctl_out_t *out);

/* Restart therapy from a clean IDLE state (new therapy epoch). */
void ctl_reset(ctl_t *c);

/* Feed-forward duty for a setpoint on a nominal line. */
double ctl_feedforward(double setpoint);

#endif
