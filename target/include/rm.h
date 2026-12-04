/*
 * rm.h - thin helpers around the QNX resource-manager framework.
 * SPDX-License-Identifier: MIT
 */
#ifndef SENTINEL_RM_H
#define SENTINEL_RM_H

#include <sys/iofunc.h>
#include <sys/dispatch.h>

/* Create the dispatch structure on a channel we own, so we can choose its
 * flags. fixed_priority != 0 adds _NTO_CHF_FIXED_PRIORITY, which DISABLES
 * client-driven priority inheritance - used only to demonstrate priority
 * inversion. */
dispatch_t *sn_dispatch_create(int fixed_priority);

/* Default I/O function table (read/devctl filled in by the caller). */
void sn_io_funcs_init(resmgr_io_funcs_t *io);

/* Register path in the pathname space. attr must have static lifetime. */
int sn_resmgr_attach(dispatch_t *dpp, const char *path, mode_t mode,
                     iofunc_attr_t *attr, const resmgr_io_funcs_t *io);

/* Receive and handle messages forever (single-threaded). */
void sn_dispatch_loop(dispatch_t *dpp) __attribute__((noreturn));

/* Reply to a devctl with an output payload (payload copied into the
 * message buffer). */
int sn_devctl_reply(resmgr_context_t *ctp, io_devctl_t *msg, const void *data, unsigned len);

#endif
