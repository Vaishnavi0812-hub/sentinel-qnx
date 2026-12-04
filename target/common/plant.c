/*
 * plant.c - analytic model of the infusion line. See plant.h.
 * SPDX-License-Identifier: MIT
 */
#include <math.h>
#include <string.h>
#include "plant.h"

double plant_efficiency(uint64_t t_ns)
{
    uint64_t bucket = t_ns / SN_EFF_BUCKET_NS;
    uint32_t x = (uint32_t)(bucket * 2654435761u);
    x ^= x >> 15; x *= 0x2c1b3c6dU; x ^= x >> 12;
    double frac = (double)(x & 0xffffu) / 65535.0;
    return SN_EFF_MIN + SN_EFF_SPAN * frac;
}

void plant_eval(const sn_world_data_t *w, uint64_t now_ns,
                double *flow_mlh, double *vol_ml)
{
    uint64_t t = w->t0_ns;
    double f = w->f0, v = w->vol0;
    uint64_t wdt = w->last_cmd_ns + SN_HW_WDT_NS;

    while (t < now_ns) {
        uint64_t next = (t / SN_EFF_BUCKET_NS + 1) * SN_EFF_BUCKET_NS;
        if (wdt > t && wdt < next) next = wdt;
        if (next > now_ns) next = now_ns;

        double u = (t >= wdt) ? 0.0 : w->u;          /* watchdog tripped */
        double target = u * SN_FLOW_MAX_MLH * plant_efficiency(t);
        double dt = (double)(next - t) / 1e9;
        double e = exp(-dt / SN_PLANT_TAU_S);

        /* integral of target + (f - target) e^{-s/tau} over [0, dt], mL/h*s -> mL */
        v += (target * dt + (f - target) * SN_PLANT_TAU_S * (1.0 - e)) / 3600.0;
        f = target + (f - target) * e;
        t = next;
    }
    if (flow_mlh) *flow_mlh = f;
    if (vol_ml) *vol_ml = v;
}

void plant_command(sn_world_data_t *w, uint64_t now_ns, double u)
{
    if (!(u >= 0.0)) u = 0.0;   /* also catches NaN */
    if (u > 1.0) u = 1.0;
    if (now_ns < w->t0_ns) now_ns = w->t0_ns;
    double f, v;
    plant_eval(w, now_ns, &f, &v);
    w->f0 = f;
    w->vol0 = v;
    w->t0_ns = now_ns;
    w->u = u;
    w->last_cmd_ns = now_ns;
    w->cmd_count++;
}

void plant_reset(sn_world_data_t *w, uint64_t now_ns)
{
    memset(w, 0, sizeof(*w));
    w->t0_ns = now_ns;
    w->last_cmd_ns = now_ns;
}
