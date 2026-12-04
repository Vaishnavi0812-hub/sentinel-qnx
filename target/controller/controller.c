/*
 * controller - the safety-critical 100 Hz infusion control loop.
 *
 * Design rules this file enforces:
 *  1. It is released by a periodic kernel timer pulse, at SN_PRIO_CONTROLLER.
 *  2. Every call into another process is bounded with TimerTimeout(): a hung
 *     driver costs at most SN_IO_TIMEOUT_NS of one period, never the loop.
 *  3. It never open()s or close()s a driver itself - those can block on a
 *     misbehaving server. Two helper threads do (re)connection off the
 *     critical path and hand ready file descriptors over atomically.
 *  4. It never waits for telemetry: status goes into a seqlock'd shared
 *     memory block that the gateway reads at its own pace.
 *  5. State is checkpointed every cycle, so a restarted controller resumes
 *     the same therapy (warm restart) instead of starting from zero.
 *
 *   controller [-p prio]
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/neutrino.h>
#include "sim.h"

#define PC_TICK (_PULSE_CODE_MINAVAIL + 20)

static sn_status_t *status;

/* ---------------- off-critical-path (re)connection ---------------- */
typedef struct {
    const char     *path;
    int             oflags;
    _Atomic int     fd;        /* >= 0: owned by the control loop        */
    _Atomic int     to_close;  /* fd the control loop abandoned          */
} link_t;

static link_t flow_link = { SN_PATH_FLOW, O_RDONLY, -1, -1 };
static link_t pump_link = { SN_PATH_PUMP, O_RDWR,   -1, -1 };

static void *reconnector(void *arg)
{
    link_t *l = arg;
    for (;;) {
        int c = atomic_exchange(&l->to_close, -1);
        if (c >= 0) close(c);                 /* may block while a hung driver lives */
        if (atomic_load(&l->fd) < 0) {
            int fd = open(l->path, l->oflags);
            if (fd >= 0) atomic_store(&l->fd, fd);
        }
        struct timespec ts = { 0, 5 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void abandon(link_t *l, int fd)
{
    atomic_store(&l->fd, -1);
    atomic_store(&l->to_close, fd);
}

/* devctl with a hard upper bound on send+reply blocking */
static int bounded_devctl(int fd, int dcmd, void *data, size_t n)
{
    uint64_t timeout = SN_IO_TIMEOUT_NS;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout, NULL);
    return devctl(fd, dcmd, data, n, NULL);
}

/* ---------------- telemetry / checkpoint ---------------- */
static sn_ctrl_data_t cd;   /* local copy, published every cycle */

static void publish(const ctl_t *c, uint32_t epoch)
{
    cd.pid = getpid();
    cd.state = c->state;
    cd.sensor = c->health;
    cd.therapy_epoch = epoch;
    cd.setpoint = c->setpoint;
    cd.filt = c->filt;
    cd.u = c->u;
    cd.integ = c->integ;
    cd.rejected_samples = c->rejected;
    cd.degraded_since_ns = c->degraded_since_ns;
    cd.updated_ns = sn_now_ns();
    sl_write_begin(&status->ctrl_seq);
    status->ctrl = cd;
    sl_write_end(&status->ctrl_seq);
}

static void restore(ctl_t *c, const sn_sup_data_t *sup)
{
    sn_ctrl_data_t prev;
    sl_read(&status->ctrl_seq, &prev, &status->ctrl, sizeof(prev));
    uint64_t now = sn_now_ns();

    /* counters are cumulative across restarts */
    cd.cycles = prev.cycles;
    cd.deadline_misses = prev.deadline_misses;
    cd.sensor_timeouts = prev.sensor_timeouts;
    cd.sensor_errors = prev.sensor_errors;
    cd.lat_max_us = prev.lat_max_us;
    memcpy(cd.lat_hist, prev.lat_hist, sizeof(cd.lat_hist));
    cd.est_volume = prev.est_volume;
    c->rejected = prev.rejected_samples;

    if (sup->therapy_running && prev.therapy_epoch == sup->therapy_epoch &&
        prev.updated_ns && now - prev.updated_ns < 2000000000ULL) {
        c->setpoint = prev.setpoint;
        c->integ = prev.integ;
        c->u = prev.u;
        if (prev.state == CS_SAFE_STOP) {
            c->state = CS_SAFE_STOP;
        } else if (prev.state != CS_IDLE) {
            /* re-validate the sensor before trusting it again */
            c->state = CS_DEGRADED;
            c->degraded_since_ns = now;
        }
        fprintf(stderr, "controller: warm restart, resuming therapy epoch %u at u=%.3f\n",
                sup->therapy_epoch, c->u);
    }
}

static void record_latency(uint64_t lat_ns)
{
    static const uint32_t bounds[SN_LAT_BUCKETS] = SN_LAT_BOUNDS_US;
    uint32_t us = (uint32_t)(lat_ns / 1000);
    cd.lat_last_us = us;
    if (us > cd.lat_max_us) cd.lat_max_us = us;
    int b = 0;
    while (b < SN_LAT_BUCKETS - 1 && us >= bounds[b]) b++;
    cd.lat_hist[b]++;
}

int main(int argc, char **argv)
{
    int prio = SN_PRIO_CONTROLLER, opt;
    while ((opt = getopt(argc, argv, "p:")) != -1) {
        if (opt == 'p') prio = atoi(optarg);
        else { fprintf(stderr, "usage: %s [-p prio]\n", argv[0]); return EXIT_FAILURE; }
    }

    status = sn_status_attach();
    if (!status) return EXIT_FAILURE;
    sl_repair(&status->ctrl_seq);

    /* helper threads run below the loop but above any best-effort load */
    sn_set_prio(prio - 5);
    pthread_t th;
    pthread_create(&th, NULL, reconnector, &flow_link);
    pthread_create(&th, NULL, reconnector, &pump_link);
    sn_set_prio(prio);

    ctl_t c;
    ctl_init(&c);
    sn_sup_data_t sup;
    sl_read(&status->sup_seq, &sup, &status->sup, sizeof(sup));
    restore(&c, &sup);
    uint32_t epoch = sup.therapy_epoch;

    /* periodic release: kernel timer -> pulse on a private channel */
    int chid = ChannelCreate(_NTO_CHF_PRIVATE);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid == -1 || coid == -1) { perror("channel"); return EXIT_FAILURE; }
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, PC_TICK, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) { perror("timer_create"); return EXIT_FAILURE; }

    uint64_t start = sn_now_ns() + SN_CTRL_PERIOD_NS;
    struct itimerspec its;
    its.it_value.tv_sec = (time_t)(start / 1000000000ULL);
    its.it_value.tv_nsec = (long)(start % 1000000000ULL);
    its.it_interval.tv_sec = 0;
    its.it_interval.tv_nsec = (long)SN_CTRL_PERIOD_NS;
    timer_settime(tid, TIMER_ABSTIME, &its, NULL);

    sn_notify_supervisor(PC_READY, P_CONTROLLER);
    fprintf(stderr, "controller: running at priority %d, period %llu us\n",
            prio, (unsigned long long)(SN_CTRL_PERIOD_NS / 1000));

    uint64_t k = 0, prev_t = start;
    for (;;) {
        struct _pulse pulse;
        if (MsgReceivePulse(chid, &pulse, sizeof(pulse), NULL) == -1) continue;
        if (pulse.code != PC_TICK) continue;

        uint64_t now = sn_now_ns();
        uint64_t release = start + k * SN_CTRL_PERIOD_NS;
        if (now >= release + SN_CTRL_PERIOD_NS) {
            /* we are more than a period late: count the skipped releases and resync */
            uint64_t behind = (now - release) / SN_CTRL_PERIOD_NS;
            cd.deadline_misses += behind;
            k += behind;
            release = start + k * SN_CTRL_PERIOD_NS;
        }
        k++;
        record_latency(now > release ? now - release : 0);
        double dt = (double)(now - prev_t) / 1e9;
        prev_t = now;

        /* ---- therapy parameters (owned and validated by the supervisor) ---- */
        sl_read(&status->sup_seq, &sup, &status->sup, sizeof(sup));
        if (sup.therapy_epoch != epoch) {
            epoch = sup.therapy_epoch;
            ctl_reset(&c);
        }

        /* ---- sense: bounded message pass to the sensor driver ---- */
        int kind = IN_DEAD;
        double meas = 0.0;
        int fd = atomic_load(&flow_link.fd);
        if (fd >= 0) {
            sn_flow_sample_t s;
            int rc = bounded_devctl(fd, DCMD_SN_FLOW_GET, &s, sizeof(s));
            if (rc == EOK) {
                kind = IN_OK;
                meas = s.mlh;
                cd.meas = s.mlh;
            } else if (rc == ETIMEDOUT) {
                kind = IN_TIMEOUT;
                cd.sensor_timeouts++;
                abandon(&flow_link, fd);
            } else {
                cd.sensor_errors++;
                abandon(&flow_link, fd);
            }
        }

        /* ---- decide ---- */
        ctl_out_t out;
        ctl_step(&c, now, (int)sup.therapy_running, sup.setpoint_mlh, kind, meas, dt, &out);
        if (out.report_fault) sn_notify_supervisor(PC_SENSOR_FAULT, (int)out.fault_health);
        if (out.state_changed) sn_notify_supervisor(PC_CTRL_STATE, (int)c.state);

        /* ---- actuate: bounded message pass to the pump driver ---- */
        fd = atomic_load(&pump_link.fd);
        if (fd >= 0) {
            sn_pump_cmd_t cmd = { c.u };
            int rc = bounded_devctl(fd, DCMD_SN_PUMP_SET, &cmd, sizeof(cmd));
            if (rc != EOK) {
                abandon(&pump_link, fd);
                sn_notify_supervisor(PC_PUMP_FAULT, rc);
            }
        }

        /* the device's own volume estimate */
        if (sup.therapy_running && c.state != CS_SAFE_STOP)
            cd.est_volume += (c.have_filt ? c.filt : c.setpoint) * dt / 3600.0;

        cd.cycles++;
        if (sn_now_ns() > release + SN_CTRL_PERIOD_NS) cd.deadline_misses++;
        publish(&c, epoch);

        if (cd.cycles % SN_HB_EVERY_CYCLES == 0) sn_notify_supervisor(PC_HEARTBEAT, P_CONTROLLER);
    }
}
