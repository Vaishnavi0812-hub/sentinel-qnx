/*
 * pumpd - isolated pump-motor driver process.
 *
 *   pumpd [-p prio]
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include "drivers.h"

int main(int argc, char **argv)
{
    int prio = SN_PRIO_DRIVER, opt;
    while ((opt = getopt(argc, argv, "p:")) != -1) {
        if (opt == 'p') prio = atoi(optarg);
        else {
            fprintf(stderr, "usage: %s [-p prio]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }
    sn_set_prio(prio);

    sn_world_t *world = sn_world_attach();
    sn_status_t *status = sn_status_attach();
    if (!world || !status) return EXIT_FAILURE;

    dispatch_t *dpp = sn_dispatch_create(0);
    pump_driver_init(world, status, NULL);
    pump_driver_attach(dpp);

    sn_notify_supervisor(PC_READY, P_PUMPD);
    sn_dispatch_loop(dpp);
}
