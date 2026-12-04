/*
 * pump_driver.c - pump-motor driver: a resource manager at
 * /dev/sentinel/pump.
 *
 *   devctl(DCMD_SN_PUMP_SET)  [write open]  set motor duty 0..1, returns applied
 *   devctl(DCMD_SN_PUMP_SAFE) [write open]  stop the motor now
 *   devctl(DCMD_SN_FAULT)     [write open]  fault injection (SF_CRASH only)
 *   read()                                  human-readable state
 *
 * Every SET also kicks the motor's hardware watchdog. If this driver dies,
 * the motor keeps running at its last duty until that watchdog trips -
 * which is why fast recovery matters.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "drivers.h"

static sn_world_t *world;
static sn_status_t *status;
static pthread_mutex_t *lock;
static iofunc_attr_t attr;
static resmgr_io_funcs_t io_funcs;
static char text[128];
static double applied;
static uint64_t commands;
static uint32_t safe_stopped;

static void publish(void)
{
    sl_write_begin(&status->pump_seq);
    status->pump.u_applied = applied;
    status->pump.commands = commands;
    status->pump.pid = getpid();
    status->pump.safe_stopped = safe_stopped;
    sl_write_end(&status->pump_seq);
}

double pump_driver_set(double u)
{
    if (lock) pthread_mutex_lock(lock);
    if (!isfinite(u) || u < 0.0) u = 0.0;    /* hard limits live in the driver too */
    if (u > 1.0) u = 1.0;
    pump_hw_write(world, u);
    applied = u;
    commands++;
    safe_stopped = 0;
    if ((commands & 15u) == 0) publish();
    if (lock) pthread_mutex_unlock(lock);
    return u;
}

void pump_driver_safe(void)
{
    if (lock) pthread_mutex_lock(lock);
    pump_hw_write(world, 0.0);
    applied = 0.0;
    safe_stopped = 1;
    publish();
    if (lock) pthread_mutex_unlock(lock);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int st = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (st != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->offset == 0)
        snprintf(text, sizeof(text), "duty=%.4f commands=%llu safe_stopped=%u\n",
                 applied, (unsigned long long)commands, safe_stopped);
    size_t len = strlen(text), off = (size_t)ocb->offset;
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
    if (!(ocb->ioflag & _IO_FLAG_WR)) return EPERM;

    switch (msg->i.dcmd) {
    case DCMD_SN_PUMP_SET: {
        sn_pump_cmd_t c;
        if (msg->i.nbytes < sizeof(c)) return EINVAL;
        memcpy(&c, _DEVCTL_DATA(msg->i), sizeof(c));
        c.u = pump_driver_set(c.u);
        return sn_devctl_reply(ctp, msg, &c, sizeof(c));
    }
    case DCMD_SN_PUMP_SAFE:
        pump_driver_safe();
        return sn_devctl_reply(ctp, msg, NULL, 0);
    case DCMD_SN_FAULT: {
        sn_fault_t f;
        if (msg->i.nbytes < sizeof(f)) return EINVAL;
        memcpy(&f, _DEVCTL_DATA(msg->i), sizeof(f));
        if (f.mode != SF_CRASH) return EINVAL;
        MsgReply(ctp->rcvid, EOK, NULL, 0);
        fprintf(stderr, "pump driver: injected fault - dereferencing NULL\n");
        volatile int *p = NULL;
        *p = 0xDEAD;
        return _RESMGR_NOREPLY;
    }
    default:
        return ENOTTY;
    }
}

void pump_driver_init(sn_world_t *w, sn_status_t *st, pthread_mutex_t *l)
{
    world = w;
    status = st;
    lock = l;
    sl_repair(&status->pump_seq);
    sl_repair(&world->seq);           /* a previous instance may have died mid-write */
    /* Driver init resets the motor controller: motor stopped until commanded. */
    pump_hw_write(world, 0.0);
    applied = 0.0;
    publish();
}

void pump_driver_attach(dispatch_t *dpp)
{
    sn_io_funcs_init(&io_funcs);
    io_funcs.read = io_read;
    io_funcs.devctl = io_devctl;
    sn_resmgr_attach(dpp, SN_PATH_PUMP, 0664, &attr, &io_funcs);
}
