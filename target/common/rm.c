/*
 * rm.c - see rm.h.
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include "rm.h"

static resmgr_connect_funcs_t connect_funcs;
static int connect_funcs_ready;

dispatch_t *sn_dispatch_create(int fixed_priority)
{
    /* Deliberately NO _NTO_CHF_UNBLOCK. With that flag, a client whose
     * TimerTimeout() expires while REPLY-blocked is not released: the kernel
     * only sends the server an unblock pulse and waits for it to reply. A
     * hung or starved driver could then still stall the controller. Without
     * the flag the kernel releases the client immediately (ETIMEDOUT), which
     * is exactly the bounded-call guarantee the control loop relies on. Our
     * handlers never hold requests, so they do not need unblock pulses. */
    unsigned flags = _NTO_CHF_DISCONNECT;
    if (fixed_priority) flags |= _NTO_CHF_FIXED_PRIORITY;
    int chid = ChannelCreate(flags);
    if (chid == -1) {
        perror("ChannelCreate");
        exit(EXIT_FAILURE);
    }
    dispatch_t *dpp = dispatch_create_channel(chid, DISPATCH_FLAG_NOLOCK);
    if (!dpp) {
        perror("dispatch_create_channel");
        exit(EXIT_FAILURE);
    }
    return dpp;
}

void sn_io_funcs_init(resmgr_io_funcs_t *io)
{
    /* default connect (open) handling is shared; each device gets its own I/O table */
    resmgr_connect_funcs_t c;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &c, _RESMGR_IO_NFUNCS, io);
    if (!connect_funcs_ready) {
        connect_funcs = c;
        connect_funcs_ready = 1;
    }
}

int sn_resmgr_attach(dispatch_t *dpp, const char *path, mode_t mode,
                     iofunc_attr_t *attr, const resmgr_io_funcs_t *io)
{
    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 2;
    rattr.msg_max_size = 1024;

    iofunc_attr_init(attr, S_IFCHR | mode, NULL, NULL);
    int id = resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, io, attr);
    if (id == -1) {
        fprintf(stderr, "resmgr_attach(%s): %s\n", path, strerror(errno));
        exit(EXIT_FAILURE);
    }
    return id;
}

void sn_dispatch_loop(dispatch_t *dpp)
{
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    if (!ctp) {
        perror("dispatch_context_alloc");
        exit(EXIT_FAILURE);
    }
    for (;;) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (c == NULL) {
            if (errno == EINTR) continue;
            perror("dispatch_block");
            continue;
        }
        ctp = c;
        dispatch_handler(ctp);
    }
}

int sn_devctl_reply(resmgr_context_t *ctp, io_devctl_t *msg, const void *data, unsigned len)
{
    memset(&msg->o, 0, sizeof(msg->o));
    msg->o.ret_val = 0;
    msg->o.nbytes = len;
    if (len) memcpy(_DEVCTL_DATA(msg->o), data, len);
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + len);
}
