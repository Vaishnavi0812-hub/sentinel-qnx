/*
 * faultctl - command-line control of a running Sentinel system, for use in
 * a QNX shell (the dashboard drives the same interfaces through the gateway).
 *
 *   faultctl status
 *   faultctl start <mL/h> | rate <mL/h> | stop | ack
 *   faultctl sensor crash|hang|stuck|noise|clear
 *   faultctl pump crash
 *   faultctl controller crash|freeze
 *   faultctl pi on|off
 *   faultctl mode isolated|monolithic
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include "sim.h"

static int usage(void)
{
    fprintf(stderr,
        "usage: faultctl status\n"
        "       faultctl start <mL/h> | rate <mL/h> | stop | ack\n"
        "       faultctl sensor crash|hang|stuck|noise|clear\n"
        "       faultctl pump crash\n"
        "       faultctl controller crash|freeze\n"
        "       faultctl pi on|off\n"
        "       faultctl mode isolated|monolithic\n");
    return 2;
}

static int sup(uint16_t cmd, uint32_t u, double d)
{
    int coid = name_open(SN_SUP_NAME, 0);
    if (coid == -1) { perror("supervisor"); return 1; }
    sn_cmd_msg_t m = { SN_MSG_CMD, cmd, u, d };
    sn_cmd_reply_t r;
    memset(&r, 0, sizeof(r));
    if (MsgSend(coid, &m, sizeof(m), &r, sizeof(r)) == -1) { perror("MsgSend"); return 1; }
    name_close(coid);
    printf("%s: %s\n", r.status == EOK ? "ok" : strerror(r.status), r.text);
    return r.status == EOK ? 0 : 1;
}

static int driver_fault(const char *path, uint32_t mode)
{
    int fd = open(path, O_RDWR);
    if (fd < 0) { perror(path); return 1; }
    sn_fault_t f = { mode };
    int rc = devctl(fd, DCMD_SN_FAULT, &f, sizeof(f), NULL);
    close(fd);
    if (rc != EOK) { fprintf(stderr, "devctl: %s\n", strerror(rc)); return 1; }
    printf("ok\n");
    return 0;
}

static int show_status(void)
{
    sn_status_t *st = sn_status_attach();
    if (!st) return 1;
    sn_sup_data_t s;
    sn_ctrl_data_t c;
    sl_read(&st->sup_seq, &s, &st->sup, sizeof(s));
    sl_read(&st->ctrl_seq, &c, &st->ctrl, sizeof(c));
    printf("mode %s   priority inheritance %s   therapy %s at %.1f mL/h   alarm %s\n",
           s.mode ? "MONOLITHIC" : "ISOLATED", s.pi_enabled ? "on" : "OFF",
           s.therapy_running ? "RUNNING" : "stopped", s.setpoint_mlh, s.alarm ? s.alarm_text : "none");
    printf("control %s  sensor %s  flow %.1f mL/h  duty %.3f  cycles %llu  misses %llu  max latency %u us\n",
           sn_ctrl_state_name(c.state), sn_sensor_health_name(c.sensor), c.filt, c.u,
           (unsigned long long)c.cycles, (unsigned long long)c.deadline_misses, c.lat_max_us);
    for (int i = 0; i < P_COUNT; i++)
        printf("  %-12s pid %-8d %-10s restarts %-3u last recovery %.1f ms\n", sn_proc_name((uint32_t)i),
               s.procs[i].pid, sn_proc_state_name(s.procs[i].state), s.procs[i].restarts, s.procs[i].last_recovery_ms);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) return usage();
    const char *v = argv[1], *a = argc > 2 ? argv[2] : "";

    if (!strcmp(v, "status")) return show_status();
    if (!strcmp(v, "start") && argc > 2) return sup(CMD_START, 0, atof(a));
    if (!strcmp(v, "rate") && argc > 2)  return sup(CMD_SET_RATE, 0, atof(a));
    if (!strcmp(v, "stop")) return sup(CMD_STOP, 0, 0);
    if (!strcmp(v, "ack"))  return sup(CMD_ACK_ALARM, 0, 0);
    if (!strcmp(v, "pi"))   return sup(CMD_SET_PI, !strcmp(a, "on"), 0);
    if (!strcmp(v, "mode")) return sup(CMD_SET_MODE, !strcmp(a, "monolithic"), 0);
    if (!strcmp(v, "sensor")) {
        static const char *names[] = { "clear", "crash", "hang", "stuck", "noise" };
        for (uint32_t m = 0; m < 5; m++) if (!strcmp(a, names[m])) return driver_fault(SN_PATH_FLOW, m);
        return usage();
    }
    if (!strcmp(v, "pump") && !strcmp(a, "crash")) return driver_fault(SN_PATH_PUMP, SF_CRASH);
    if (!strcmp(v, "controller")) {
        sn_status_t *st = sn_status_attach();
        if (!st) return 1;
        uint32_t id = st->sup.mode == MODE_MONOLITHIC ? P_MONOLITH : P_CONTROLLER;
        if (!strcmp(a, "crash"))  return sup(CMD_KILL_COMPONENT, id | (SIGSEGV << 8), 0);
        if (!strcmp(a, "freeze")) return sup(CMD_KILL_COMPONENT, id | (SIGSTOP << 8), 0);
    }
    return usage();
}
