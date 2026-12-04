/*
 * flowsensord - isolated flow-sensor driver process.
 *
 *   flowsensord [-p prio] [-F]
 *     -p  base priority (default 10; it serves the controller at the
 *         controller's priority thanks to message-passing priority inheritance)
 *     -F  create the channel with _NTO_CHF_FIXED_PRIORITY, i.e. turn priority
 *         inheritance OFF - for the priority-inversion demonstration only.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "drivers.h"

int main(int argc, char **argv)
{
    int prio = SN_PRIO_DRIVER, fixed = 0, opt;
    while ((opt = getopt(argc, argv, "p:F")) != -1) {
        switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'F': fixed = 1; break;
        default:
            fprintf(stderr, "usage: %s [-p prio] [-F]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }
    sn_set_prio(prio);

    sn_world_t *world = sn_world_attach();
    sn_status_t *status = sn_status_attach();
    if (!world || !status) return EXIT_FAILURE;

    dispatch_t *dpp = sn_dispatch_create(fixed);
    flow_driver_init(world, status, fixed, NULL);
    flow_driver_attach(dpp);

    sn_notify_supervisor(PC_READY, P_FLOWSENSORD);
    sn_dispatch_loop(dpp);
}
