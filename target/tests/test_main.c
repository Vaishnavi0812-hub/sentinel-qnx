/*
 * Host unit tests for the QNX-independent parts of Sentinel: the plant
 * physics and the control/safety state machine. Runs on any C11 compiler:
 *     make -C target test        (or: cc -std=c11 -Iinclude tests/test_main.c common/plant.c common/control.c -lm)
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "plant.h"
#include "control.h"

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
    printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define SEC 1000000000ULL
#define MS  1000000ULL
#define T0  (100 * SEC)

/* deterministic gaussian noise */
static uint32_t rng = 12345;
static double urand(void) { rng = rng * 1664525u + 1013904223u; return ((rng >> 8) + 0.5) / 16777216.0; }
static double gauss(void) { return sqrt(-2.0 * log(urand())) * cos(6.283185307179586 * urand()); }

/* ------------------------------------------------------------------ */
static void test_plant_basics(void)
{
    printf("plant: step response, volume, watchdog\n");
    sn_world_data_t w; plant_reset(&w, T0);
    double f, v;
    plant_eval(&w, T0 + 5 * SEC, &f, &v);
    CHECK(f == 0.0 && v == 0.0, "idle plant must stay at zero (f=%g v=%g)", f, v);

    /* Command 50 % and keep kicking the watchdog every 10 ms for 3 tau. */
    uint64_t t = T0;
    for (int i = 0; i < 100; i++, t += 10 * MS) plant_command(&w, t, 0.5);
    plant_eval(&w, t, &f, &v);
    double expect = 0.5 * SN_FLOW_MAX_MLH * plant_efficiency(t - 1);
    CHECK(fabs(f - expect) / expect < 0.05, "flow should approach target: f=%g expect=%g", f, expect);
    CHECK(v > 0.0, "volume must accumulate");

    /* Volume must not depend on how often we sample (analytic model). */
    sn_world_data_t a, b; plant_reset(&a, T0); plant_command(&a, T0, 0.4);
    b = a;
    double va, vb;
    for (uint64_t s = T0; s <= T0 + 400 * MS; s += 7 * MS) plant_eval(&a, s, NULL, &va);
    plant_eval(&a, T0 + 400 * MS, NULL, &va);
    plant_eval(&b, T0 + 400 * MS, NULL, &vb);
    CHECK(fabs(va - vb) < 1e-12, "sampling must not change volume (%g vs %g)", va, vb);

    /* Hardware watchdog: no kicks for > 500 ms => motor stops. */
    plant_reset(&w, T0); plant_command(&w, T0, 1.0);
    plant_eval(&w, T0 + 3 * SEC, &f, &v);
    CHECK(f < 1.0, "motor must coast to stop after watchdog (f=%g)", f);
    double v1; plant_eval(&w, T0 + 30 * SEC, NULL, &v1);
    CHECK(v1 - v < 1e-3, "no meaningful delivery after watchdog stop (%g mL)", v1 - v);
    /* about 0.5 s at ~450 mL/h + decay => ~0.06..0.12 mL */
    CHECK(v > 0.03 && v < 0.2, "delivered volume before watchdog plausible (%g mL)", v);

    /* Clamping and NaN */
    plant_reset(&w, T0); plant_command(&w, T0, NAN);
    CHECK(w.u == 0.0, "NaN command must become 0");
    plant_command(&w, T0 + MS, 7.0);
    CHECK(w.u == 1.0, "command must clamp to 1");
    plant_command(&w, T0 + 2 * MS, -3.0);
    CHECK(w.u == 0.0, "command must clamp to 0");

    /* Efficiency always in its documented band */
    int in_band = 1;
    for (uint64_t s = 0; s < 1000 * SEC; s += SEC) {
        double e = plant_efficiency(s);
        if (e < SN_EFF_MIN - 1e-9 || e > SN_EFF_MIN + SN_EFF_SPAN + 1e-9) in_band = 0;
    }
    CHECK(in_band, "efficiency outside band");
}

/* ------------------------------------------------------------------ */
/* Closed-loop harness: controller + plant at 100 Hz.                 */
/* ------------------------------------------------------------------ */
typedef enum { F_NONE, F_DEAD, F_TIMEOUT, F_STUCK, F_SPIKES, F_GARBAGE } fault_t;

typedef struct {
    sn_world_data_t w;
    ctl_t c;
    uint64_t t;
    double sp;
    int reports, transitions;
    uint32_t last_report;
    double stuck_val;
} sim_t;

static void sim_init(sim_t *s, double sp)
{
    memset(s, 0, sizeof(*s));
    s->t = T0;
    s->sp = sp;
    plant_reset(&s->w, T0);
    ctl_init(&s->c);
}

static void sim_run(sim_t *s, double seconds, fault_t fault)
{
    int n = (int)(seconds * 100 + 0.5);
    for (int i = 0; i < n; i++) {
        s->t += 10 * MS;
        double f;
        plant_eval(&s->w, s->t, &f, NULL);
        double meas = f + 1.5 * gauss();
        int kind = IN_OK;
        switch (fault) {
        case F_DEAD:    kind = IN_DEAD; break;
        case F_TIMEOUT: kind = IN_TIMEOUT; break;
        case F_STUCK:   meas = s->stuck_val; break;
        case F_SPIKES:  if (urand() < 0.06) meas += (urand() < 0.5 ? -1 : 1) * 300.0; break;
        case F_GARBAGE: meas = 9999.0; break;
        default: break;
        }
        if (fault != F_STUCK) s->stuck_val = round(meas * 10) / 10;
        ctl_out_t out;
        ctl_step(&s->c, s->t, 1, s->sp, kind, meas, 0.01, &out);
        if (out.report_fault) { s->reports++; s->last_report = out.fault_health; }
        if (out.state_changed) s->transitions++;
        plant_command(&s->w, s->t, s->c.u);
    }
}

static double sim_dose_error_pct(sim_t *s, double vol_start, uint64_t t_start)
{
    double v; plant_eval(&s->w, s->t, NULL, &v);
    double presc = s->sp * (double)(s->t - t_start) / 1e9 / 3600.0;
    return 100.0 * ((v - vol_start) - presc) / presc;
}

static void test_closed_loop(void)
{
    printf("control: closed-loop accuracy against drifting line efficiency\n");
    sim_t s; sim_init(&s, 120.0);
    sim_run(&s, 120.0, F_NONE);
    double err = sim_dose_error_pct(&s, 0.0, T0);
    CHECK(fabs(err) < 1.0, "2-minute dose error should be < 1 %% (got %.3f %%)", err);
    CHECK(s.c.state == CS_NORMAL, "should remain NORMAL");
    CHECK(s.reports == 0, "no faults expected (got %d)", s.reports);

    /* Open-loop for comparison: the same line without feedback drifts. */
    sn_world_data_t w; plant_reset(&w, T0);
    uint64_t t = T0;
    for (int i = 0; i < 12000; i++) { t += 10 * MS; plant_command(&w, t, ctl_feedforward(120.0)); }
    double v; plant_eval(&w, t, NULL, &v);
    double ol = 100.0 * (v - 4.0) / 4.0;
    printf("  closed-loop error %.3f %%, open-loop error %.3f %%\n", err, ol);
    CHECK(fabs(ol) > fabs(err), "feedback must beat open loop");
}

static void test_sensor_death_ride_through(void)
{
    printf("control: sensor driver dies for 200 ms, then returns\n");
    sim_t s; sim_init(&s, 120.0);
    sim_run(&s, 10.0, F_NONE);
    double v0; plant_eval(&s.w, s.t, NULL, &v0); uint64_t t0 = s.t;
    sim_run(&s, 0.2, F_DEAD);
    CHECK(s.c.state == CS_DEGRADED, "must be DEGRADED while sensor is dead");
    CHECK(s.reports == 1 && s.last_report == SH_DEAD, "exactly one DEAD report (got %d)", s.reports);
    CHECK(s.c.u > 0.1, "must keep infusing open-loop (u=%g)", s.c.u);
    sim_run(&s, 1.0, F_NONE);
    CHECK(s.c.state == CS_NORMAL, "must recover to NORMAL");
    sim_run(&s, 20.0, F_NONE);
    double err = sim_dose_error_pct(&s, v0, t0);
    CHECK(fabs(err) < 1.0, "dose error across outage < 1 %% (got %.3f %%)", err);
}

static void test_hang_then_safe_stop(void)
{
    printf("control: sensor hangs beyond the ride-through window => SAFE_STOP\n");
    sim_t s; sim_init(&s, 120.0);
    sim_run(&s, 5.0, F_NONE);
    sim_run(&s, 2.5, F_TIMEOUT);
    CHECK(s.c.state == CS_DEGRADED, "2.5 s of timeouts: still riding through");
    sim_run(&s, 1.0, F_TIMEOUT);
    CHECK(s.c.state == CS_SAFE_STOP, "> 3 s: must SAFE_STOP");
    CHECK(s.c.u == 0.0, "SAFE_STOP must command zero");
    sim_run(&s, 2.0, F_NONE);
    CHECK(s.c.state == CS_SAFE_STOP, "SAFE_STOP is latched until a new therapy");
    ctl_reset(&s.c);
    sim_run(&s, 2.0, F_NONE);
    CHECK(s.c.state == CS_NORMAL, "new therapy restarts cleanly");
}

static void test_stuck_sensor(void)
{
    printf("control: stuck sensor is detected\n");
    sim_t s; sim_init(&s, 120.0);
    sim_run(&s, 5.0, F_NONE);
    sim_run(&s, 0.5, F_STUCK);
    CHECK(s.c.state == CS_DEGRADED, "stuck value must degrade (state=%u)", s.c.state);
    CHECK(s.last_report == SH_STUCK, "report must say STUCK (got %u)", s.last_report);
}

static void test_spikes_rejected(void)
{
    printf("control: sporadic spikes are rejected without losing accuracy\n");
    sim_t s; sim_init(&s, 200.0);
    sim_run(&s, 5.0, F_NONE);
    double v0; plant_eval(&s.w, s.t, NULL, &v0); uint64_t t0 = s.t;
    sim_run(&s, 60.0, F_SPIKES);
    CHECK(s.c.rejected > 100, "spikes must be rejected (rejected=%llu)", (unsigned long long)s.c.rejected);
    double err = sim_dose_error_pct(&s, v0, t0);
    CHECK(fabs(err) < 1.5, "dose error with spikes < 1.5 %% (got %.3f %%)", err);
}

static void test_garbage(void)
{
    printf("control: out-of-range values are implausible\n");
    sim_t s; sim_init(&s, 120.0);
    sim_run(&s, 3.0, F_NONE);
    sim_run(&s, 0.05, F_GARBAGE);
    CHECK(s.c.state == CS_DEGRADED && s.last_report == SH_IMPLAUSIBLE, "garbage => IMPLAUSIBLE");
    ctl_out_t out; ctl_step(&s.c, s.t + 10 * MS, 1, 120.0, IN_OK, NAN, 0.01, &out);
    CHECK(s.c.u >= 0.0 && s.c.u <= 1.0, "NaN sample must not corrupt output");
}

static void test_idle_and_setpoint(void)
{
    printf("control: idle commands zero; setpoint change tracks\n");
    ctl_t c; ctl_init(&c); ctl_out_t out;
    ctl_step(&c, T0, 0, 120.0, IN_OK, 0.0, 0.01, &out);
    CHECK(c.u == 0.0 && c.state == CS_IDLE, "not running => idle, zero");
    sim_t s; sim_init(&s, 50.0);
    sim_run(&s, 10.0, F_NONE);
    s.sp = 300.0;
    sim_run(&s, 10.0, F_NONE);
    double f; plant_eval(&s.w, s.t, &f, NULL);
    CHECK(fabs(f - 300.0) < 10.0, "tracks new setpoint (f=%g)", f);
    CHECK(s.c.state == CS_NORMAL, "a commanded setpoint step is not a sensor fault");
}

int main(void)
{
    test_plant_basics();
    test_closed_loop();
    test_sensor_death_ride_through();
    test_hang_then_safe_stop();
    test_stuck_sensor();
    test_spikes_rejected();
    test_garbage();
    test_idle_and_setpoint();
    printf("\n%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
