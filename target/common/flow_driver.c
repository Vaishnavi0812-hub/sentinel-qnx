/*
 * flow_driver.c - flow-sensor driver: a resource manager at
 * /dev/sentinel/flow.
 *
 *   read()                              human-readable sample ("cat" it)
 *   devctl(DCMD_SN_FLOW_GET)            binary sample for the controller
 *   devctl(DCMD_SN_FAULT) [write open]  fault injection (test hook)
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "drivers.h"

static sensor_sim_t sim;
static sn_world_t *world;
static sn_status_t *status;
static int fixed_prio;
static pthread_mutex_t *lock;
static iofunc_attr_t attr;
static resmgr_io_funcs_t io_funcs;
static char text[128];

static void publish(void)
{
    sl_write_begin(&status->sensor_seq);
    status->sensor.fault_mode = sim.fault;
    status->sensor.fixed_priority = (uint32_t)fixed_prio;
    status->sensor.samples = sim.seq;
    status->sensor.pid = getpid();
    sl_write_end(&status->sensor_seq);
}

void flow_driver_sample(sn_flow_sample_t *out)
{
    if (lock) pthread_mutex_lock(lock);
    if (sim.fault == SF_HANG || sim.fault == SF_CRASH)
        sensor_sim_misbehave(sim.fault);          /* does not return */
    sensor_sim_sample(&sim, world, out);
    if ((sim.seq & 15u) == 0) publish();
    if (lock) pthread_mutex_unlock(lock);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;

    /* one line per open: "cat /dev/sentinel/flow" prints a sample and ends */
    if (ocb->offset == 0) {
        sn_flow_sample_t s;
        flow_driver_sample(&s);
        snprintf(text, sizeof(text), "flow_mlh=%.1f seq=%u fault=%u priority_inheritance=%s\n",
                 s.mlh, s.seq, s.flags, fixed_prio ? "off" : "on");
    }
    size_t len = strlen(text);
    size_t off = (size_t)ocb->offset;
    size_t n = off < len ? len - off : 0;
    if (n > msg->i.nbytes) n = msg->i.nbytes;
    ocb->offset += n;
    _IO_SET_READ_NBYTES(ctp, n);
    if (n == 0) return _RESMGR_NPARTS(0);
    return _RESMGR_PTR(ctp, text + off, n);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, iofunc_ocb_t *ocb)
{
    int st = iofunc_devctl_default(ctp, msg, ocb);
    if (st != _RESMGR_DEFAULT) return st;

    switch (msg->i.dcmd) {
    case DCMD_SN_FLOW_GET: {
        sn_flow_sample_t s;
        flow_driver_sample(&s);
        return sn_devctl_reply(ctp, msg, &s, sizeof(s));
    }
    case DCMD_SN_FAULT: {
        sn_fault_t f;
        if (!(ocb->ioflag & _IO_FLAG_WR)) return EPERM;
        if (msg->i.nbytes < sizeof(f)) return EINVAL;
        memcpy(&f, _DEVCTL_DATA(msg->i), sizeof(f));
        if (f.mode > SF_NOISE) return EINVAL;
        if (lock) pthread_mutex_lock(lock);
        sim.fault = f.mode;
        publish();
        if (lock) pthread_mutex_unlock(lock);
        if (f.mode == SF_CRASH) {
            /* acknowledge first so the injector sees success, then die */
            MsgReply(ctp->rcvid, EOK, NULL, 0);
            sensor_sim_misbehave(SF_CRASH);
        }
        /* SF_HANG takes effect on the next sample request */
        return sn_devctl_reply(ctp, msg, NULL, 0);
    }
    default:
        return ENOTTY;
    }
}

void flow_driver_init(sn_world_t *w, sn_status_t *st, int fixed_priority, pthread_mutex_t *l)
{
    world = w;
    status = st;
    fixed_prio = fixed_priority;
    lock = l;
    sl_repair(&status->sensor_seq);
    sensor_sim_init(&sim, (uint32_t)(getpid() ^ (uint32_t)sn_now_ns()));
    publish();
}

void flow_driver_attach(dispatch_t *dpp)
{
    sn_io_funcs_init(&io_funcs);
    io_funcs.read = io_read;
    io_funcs.devctl = io_devctl;
    sn_resmgr_attach(dpp, SN_PATH_FLOW, 0664, &attr, &io_funcs);
}
