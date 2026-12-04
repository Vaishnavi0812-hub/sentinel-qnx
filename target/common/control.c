/*
 * control.c - see control.h.
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <string.h>
#include "control.h"
#include "plant.h"


double ctl_feedforward(double setpoint)
{
    return setpoint / (SN_FLOW_MAX_MLH * SN_EFF_NOMINAL);
}

void ctl_init(ctl_t *c)
{
    memset(c, 0, sizeof(*c));
    c->state = CS_IDLE;
    c->health = SH_OK;
}

void ctl_reset(ctl_t *c)
{
    uint64_t rejected = c->rejected;
    ctl_init(c);
    c->rejected = rejected;
}

static double clamp(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Classify a successfully read sample. Returns SH_OK or the reason it is
 * rejected. Updates the stuck detector. */
static uint32_t classify(ctl_t *c, double meas)
{
    double prev = c->last_meas;
    int have_prev = c->have_last;

    if (!isfinite(meas) || meas < CTL_RANGE_LO || meas > CTL_RANGE_HI) {
        c->same_run = 0;
        return SH_IMPLAUSIBLE;
    }
    if (have_prev && meas == prev) c->same_run++;
    else c->same_run = 0;
    c->last_meas = meas;
    c->have_last = 1;

    if (c->same_run >= CTL_STUCK_N) return SH_STUCK;

    /* While the filter is valid compare against it; while recovering compare
     * consecutive raw samples, so a stale filter cannot lock us out. */
    if (c->have_filt) {
        if (fabs(meas - c->filt) > CTL_JUMP_MLH) return SH_SPIKE;
    } else if (have_prev) {
        if (fabs(meas - prev) > CTL_JUMP_MLH) return SH_SPIKE;
    }
    return SH_OK;
}

void ctl_step(ctl_t *c, uint64_t now_ns, int running, double setpoint,
              int kind, double meas, double dt_s, ctl_out_t *out)
{
    uint32_t before = c->state;
    memset(out, 0, sizeof(*out));

    if (!(dt_s > 0.0) || dt_s > 1.0) dt_s = 0.01;
    if (!isfinite(setpoint) || setpoint < 0.0) setpoint = 0.0;

    if (!running) {
        if (c->state != CS_IDLE) ctl_reset(c);
        c->u = 0.0;
        goto done;
    }
    c->setpoint = setpoint;

    if (c->state == CS_SAFE_STOP) {      /* latched until a new therapy */
        c->u = 0.0;
        goto done;
    }
    if (c->state == CS_IDLE) c->state = CS_NORMAL;

    /* ---- 1. judge the sample ---- */
    int good = 0, hard = 0;
    if (kind == IN_TIMEOUT)      { c->health = SH_TIMEOUT; hard = 1; }
    else if (kind == IN_DEAD)    { c->health = SH_DEAD;    hard = 1; }
    else {
        uint32_t h = classify(c, meas);
        if (h == SH_OK) good = 1;
        else c->rejected++;
        c->health = h;
    }

    if (good) {
        c->bad_run = 0;
        c->good_run++;
    } else {
        c->good_run = 0;
        c->bad_run++;
    }

    /* ---- 2. safety state machine ---- */
    if (c->state == CS_NORMAL) {
        if (hard || c->bad_run >= CTL_BAD_N) {
            c->state = CS_DEGRADED;
            c->degraded_since_ns = now_ns;
            c->have_filt = 0;            /* filter is no longer trustworthy */
            out->report_fault = 1;
            out->fault_health = c->health;
        } else if (good) {
            c->filt = c->have_filt ? c->filt + CTL_FILTER_ALPHA * (meas - c->filt) : meas;
            c->have_filt = 1;
        }
    } else if (c->state == CS_DEGRADED) {
        if (c->good_run >= CTL_RECOVER_N) {
            c->state = CS_NORMAL;
            c->filt = meas;
            c->have_filt = 1;
            c->bad_run = 0;
            c->health = SH_OK;
        } else if (now_ns - c->degraded_since_ns > CTL_RIDE_THROUGH_NS) {
            c->state = CS_SAFE_STOP;
            c->u = 0.0;
            c->integ = 0.0;
            goto done;
        }
    }

    /* ---- 3. control law ---- */
    double ff = ctl_feedforward(setpoint);
    if (c->state == CS_NORMAL && c->have_filt) {
        double e = setpoint - c->filt;
        double integ = clamp(c->integ + CTL_KI * e * dt_s, -CTL_INTEG_LIMIT, CTL_INTEG_LIMIT);
        double u = ff + CTL_KP * e + integ;
        /* conditional integration: do not wind up against saturation */
        if ((u > 1.0 && e > 0) || (u < 0.0 && e < 0)) integ = c->integ;
        c->integ = integ;
        c->u = clamp(ff + CTL_KP * e + c->integ, 0.0, 1.0);
    } else {
        /* Open-loop ride-through: feed-forward plus the learned correction.
         * The integrator holds the line's recent efficiency error, so this
         * stays accurate for the few seconds we allow. */
        c->u = clamp(ff + c->integ, 0.0, 1.0);
    }

done:
    out->state_changed = (c->state != before);
}
