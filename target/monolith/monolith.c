/*
 * monolith - the SAME driver and control code as the isolated build, linked
 * into ONE process: the architecture of a flat-address-space RTOS or of
 * drivers living in a monolithic kernel.
 *
 * It exists only as the experimental control for the demo:
 *   - a driver crash (SIGSEGV) takes the control loop down with it;
 *   - a driver hang blocks the control loop, because a function call cannot
 *     be bounded the way a QNX message pass can;
 *   - recovery is only possible by a watchdog reboot of everything.
 *
 * The fault-injection interface (/dev/sentinel/flow, /dev/sentinel/pump)
 * is identical, so the same buttons drive both architectures.
 *
 *   monolith [-p prio]
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include "drivers.h"

#define PC_TICK (_PULSE_CODE_MINAVAIL + 20)

static pthread_mutex_t flow_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t pump_lock = PTHREAD_MUTEX_INITIALIZER;

static void *driver_thread(void *arg)
{
    sn_set_prio(SN_PRIO_DRIVER);
    sn_dispatch_loop((dispatch_t *)arg);
}

int main(int argc, char **argv)
{
    int prio = SN_PRIO_CONTROLLER, opt;
    while ((opt = getopt(argc, argv, "p:")) != -1) {
        if (opt == 'p') prio = atoi(optarg);
        else { fprintf(stderr, "usage: %s [-p prio]\n", argv[0]); return EXIT_FAILURE; }
    }

    sn_world_t *world = sn_world_attach();
    sn_status_t *status = sn_status_attach();
    if (!world || !status) return EXIT_FAILURE;
    sl_repair(&status->ctrl_seq);

    /* drivers: in-process modules, one dispatch thread serving both paths */
    dispatch_t *dpp = sn_dispatch_create(0);
    flow_driver_init(world, status, 0, &flow_lock);
    pump_driver_init(world, status, &pump_lock);
    flow_driver_attach(dpp);
    pump_driver_attach(dpp);
    pthread_t th;
    pthread_create(&th, NULL, driver_thread, dpp);

    sn_set_prio(prio);
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, PC_TICK, 0);
    timer_t tid;
    if (chid == -1 || coid == -1 || timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) {
        perror("timer");
        return EXIT_FAILURE;
    }
    uint64_t start = sn_now_ns() + SN_CTRL_PERIOD_NS;
    struct itimerspec its = {
        .it_value = { (time_t)(start / 1000000000ULL), (long)(start % 1000000000ULL) },
        .it_interval = { 0, (long)SN_CTRL_PERIOD_NS },
    };
    timer_settime(tid, TIMER_ABSTIME, &its, NULL);

    ctl_t c;
    ctl_init(&c);
    sn_ctrl_data_t cd;
    sl_read(&status->ctrl_seq, &cd, &status->ctrl, sizeof(cd));  /* keep counters */
    sn_sup_data_t sup;
    sl_read(&status->sup_seq, &sup, &status->sup, sizeof(sup));
    uint32_t epoch = sup.therapy_epoch;
    static const uint32_t bounds[SN_LAT_BUCKETS] = SN_LAT_BOUNDS_US;

    sn_notify_supervisor(PC_READY, P_MONOLITH);
    fprintf(stderr, "monolith: drivers and control loop in one process (pid %d)\n", getpid());

    uint64_t k = 0, prev_t = start;
    for (;;) {
        struct _pulse pulse;
        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), NULL) == -1 || pulse.code != PC_TICK) continue;
        uint64_t now = sn_now_ns();
        uint64_t release = start + k * SN_CTRL_PERIOD_NS;
        if (now >= release + SN_CTRL_PERIOD_NS) {
            uint64_t behind = (now - release) / SN_CTRL_PERIOD_NS;
            cd.deadline_misses += behind;
            k += behind;
            release = start + k * SN_CTRL_PERIOD_NS;
        }
        k++;
        uint32_t us = (uint32_t)((now > release ? now - release : 0) / 1000);
        cd.lat_last_us = us;
        if (us > cd.lat_max_us) cd.lat_max_us = us;
        int b = 0;
        while (b < SN_LAT_BUCKETS - 1 && us >= bounds[b]) b++;
        cd.lat_hist[b]++;
        double dt = (double)(now - prev_t) / 1e9;
        prev_t = now;

        sl_read(&status->sup_seq, &sup, &status->sup, sizeof(sup));
        if (sup.therapy_epoch != epoch) { epoch = sup.therapy_epoch; ctl_reset(&c); }

        /* a plain function call: cannot be bounded, cannot be isolated */
        sn_flow_sample_t s;
        flow_driver_sample(&s);
        cd.meas = s.mlh;

        ctl_out_t out;
        ctl_step(&c, now, (int)sup.therapy_running, sup.setpoint_mlh, IN_OK, s.mlh, dt, &out);
        if (out.report_fault) sn_notify_supervisor(PC_SENSOR_FAULT, (int)out.fault_health);
        if (out.state_changed) sn_notify_supervisor(PC_CTRL_STATE, (int)c.state);

        pump_driver_set(c.u);

        if (sup.therapy_running && c.state != CS_SAFE_STOP)
            cd.est_volume += (c.have_filt ? c.filt : c.setpoint) * dt / 3600.0;
        cd.cycles++;
        if (sn_now_ns() > release + SN_CTRL_PERIOD_NS) cd.deadline_misses++;

        cd.pid = getpid();
        cd.state = c.state;
        cd.sensor = c.health;
        cd.therapy_epoch = epoch;
        cd.setpoint = c.setpoint;
        cd.filt = c.filt;
        cd.u = c.u;
        cd.integ = c.integ;
        cd.rejected_samples = c.rejected;
        cd.degraded_since_ns = c.degraded_since_ns;
        cd.updated_ns = sn_now_ns();
        sl_write_begin(&status->ctrl_seq);
        status->ctrl = cd;
        sl_write_end(&status->ctrl_seq);

        if (cd.cycles % SN_HB_EVERY_CYCLES == 0) sn_notify_supervisor(PC_HEARTBEAT, P_MONOLITH);
    }
}
