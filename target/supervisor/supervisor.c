/*
 * supervisor - root of the Sentinel system.
 *
 *  - creates the shared-memory world and status blocks
 *  - spawns and supervises the components; restarts any that die, and
 *    kills+restarts any that hang (heartbeat pulses or a fault report)
 *  - owns therapy parameters: the only process that may change them, and it
 *    validates every request (drug-library hard limits)
 *  - keeps the event log the dashboard shows
 *
 * Isolated mode supervises pumpd, flowsensord and controller individually.
 * Monolithic mode supervises the single monolith process; any failure there
 * costs a full (simulated) watchdog reboot.
 *
 *   supervisor [-m isolated|monolithic] [-r reboot_seconds] [-b bindir]
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include "sim.h"

extern char **environ;

#define RESTART_WINDOW_NS   60000000000ULL
#define RESTART_BUDGET      20
#define STARTUP_GRACE_NS    1000000000ULL

typedef struct {
    const char *bin;
    int         prio;
    pid_t       pid;
    uint64_t    exit_ns;          /* when the last exit was detected      */
    uint64_t    restart_at_ns;    /* 0 = not scheduled                    */
    uint64_t    last_hb_ns;
    uint64_t    window_start_ns;
    uint32_t    window_restarts;
    int         expected_exit;    /* we killed it on purpose (mode/PI)    */
    int         heartbeats;       /* supervised by heartbeat              */
} comp_t;

static comp_t comps[P_COUNT] = {
    [P_PUMPD]       = { "pumpd",       SN_PRIO_DRIVER,     0, 0, 0, 0, 0, 0, 0, 0 },
    [P_FLOWSENSORD] = { "flowsensord", SN_PRIO_DRIVER,     0, 0, 0, 0, 0, 0, 0, 0 },
    [P_CONTROLLER]  = { "controller",  SN_PRIO_CONTROLLER, 0, 0, 0, 0, 0, 0, 0, 1 },
    [P_MONOLITH]    = { "monolith",    SN_PRIO_CONTROLLER, 0, 0, 0, 0, 0, 0, 0, 1 },
};

static char bindir[PATH_MAX];
static sn_status_t *status;
static sn_world_t *world;
static sn_sup_data_t S;          /* authoritative copy; published on change */
static int self_coid = -1;

/* --------------------------------------------------------------- */
static void publish(void)
{
    sl_write_begin(&status->sup_seq);
    status->sup = S;
    sl_write_end(&status->sup_seq);
}

static void logev(uint32_t level, const char *fmt, ...)
{
    sn_event_t *e = &S.events[S.ev_next_id % SN_EVENTS];
    e->id = S.ev_next_id++;
    e->level = level;
    e->t_ns = sn_now_ns();
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->text, sizeof(e->text), fmt, ap);
    va_end(ap);
    fprintf(stderr, "[%8.3f] %s\n", (double)(e->t_ns - S.boot_ns) / 1e9, e->text);
    publish();
}

static void raise_alarm(const char *text)
{
    if (!S.alarm) {
        S.alarm = 1;
        snprintf(S.alarm_text, sizeof(S.alarm_text), "%s", text);
    }
    logev(LV_CRIT, "ALARM: %s", text);
}

static int in_mode(int id)
{
    return S.mode == MODE_MONOLITHIC ? id == P_MONOLITH : id != P_MONOLITH;
}

static double true_volume_now(void)
{
    sn_world_data_t w;
    double v;
    sl_read(&world->seq, &w, &world->d, sizeof(w));
    plant_eval(&w, sn_now_ns(), NULL, &v);
    return v;
}

/* --------------------------------------------------------------- */
/* Process management                                              */
/* --------------------------------------------------------------- */
static void spawn_comp(int id)
{
    comp_t *c = &comps[id];
    char path[PATH_MAX], prio[16];
    snprintf(path, sizeof(path), "%s/%s", bindir, c->bin);
    snprintf(prio, sizeof(prio), "%d", c->prio);
    char *argv[6] = { (char *)c->bin, "-p", prio, NULL, NULL, NULL };
    if (id == P_FLOWSENSORD && !S.pi_enabled) argv[3] = "-F";

    pid_t pid;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc != 0) {
        logev(LV_CRIT, "cannot spawn %s: %s", path, strerror(rc));
        S.procs[id].state = PS_FAILED;
        publish();
        return;
    }
    c->pid = pid;
    c->restart_at_ns = 0;
    c->expected_exit = 0;
    c->last_hb_ns = sn_now_ns();
    S.procs[id].pid = pid;
    S.procs[id].prio = (uint32_t)c->prio;
    S.procs[id].started_ns = c->last_hb_ns;
    S.procs[id].state = PS_STARTING;
    publish();
}

static void kill_comp(int id, int sig, int expected)
{
    comp_t *c = &comps[id];
    if (c->pid > 0) {
        c->expected_exit = expected;
        kill(c->pid, sig);
    }
}

/* Bring the running set in line with the mode and any scheduled restarts. */
static void reconcile(void)
{
    uint64_t now = sn_now_ns();
    int leftovers = 0;
    for (int id = 0; id < P_COUNT; id++) {
        if (!in_mode(id) && comps[id].pid > 0) {
            kill_comp(id, SIGKILL, 1);
            leftovers = 1;
        }
    }
    /* after a mode switch, start the new set only once the old one is gone
     * (two drivers must never own the same /dev path) */
    if (leftovers) return;
    for (int id = 0; id < P_COUNT; id++) {
        comp_t *c = &comps[id];
        if (!in_mode(id) || c->pid > 0) continue;
        uint32_t st = S.procs[id].state;
        if (st == PS_FAILED) continue;
        if (st == PS_DOWN || (c->restart_at_ns && now >= c->restart_at_ns)) spawn_comp(id);
    }
}

static void on_child_exit(pid_t pid, int wstatus)
{
    int id;
    for (id = 0; id < P_COUNT; id++)
        if (comps[id].pid == pid) break;
    if (id == P_COUNT) return;

    comp_t *c = &comps[id];
    uint64_t now = sn_now_ns();
    c->pid = 0;
    c->exit_ns = now;
    S.procs[id].pid = 0;

    char how[48];
    if (WIFSIGNALED(wstatus)) snprintf(how, sizeof(how), "killed by signal %d%s", WTERMSIG(wstatus),
                                       WTERMSIG(wstatus) == SIGSEGV ? " (SIGSEGV)" : "");
    else snprintf(how, sizeof(how), "exited with status %d", WEXITSTATUS(wstatus));

    if (c->expected_exit || !in_mode(id)) {
        S.procs[id].state = PS_DOWN;
        c->restart_at_ns = 0;
        c->exit_ns = 0;
        publish();
        reconcile();
        return;
    }

    /* restart budget: a component that keeps dying is not restarted forever */
    if (now - c->window_start_ns > RESTART_WINDOW_NS) {
        c->window_start_ns = now;
        c->window_restarts = 0;
    }
    if (++c->window_restarts > RESTART_BUDGET) {
        S.procs[id].state = PS_FAILED;
        logev(LV_CRIT, "%s %s - restart budget exhausted", c->bin, how);
        raise_alarm("Component keeps failing - infusion stopped");
        int fd = open(SN_PATH_PUMP, O_RDWR);
        if (fd >= 0) { devctl(fd, DCMD_SN_PUMP_SAFE, NULL, 0, NULL); close(fd); }
        return;
    }

    S.procs[id].restarts++;
    if (S.mode == MODE_MONOLITHIC) {
        S.procs[id].state = PS_REBOOTING;
        c->restart_at_ns = now + S.reboot_delay_ns;
        logev(LV_CRIT, "monolith %s - whole device lost; watchdog reboot (%.0f s)",
              how, (double)S.reboot_delay_ns / 1e9);
        if (S.therapy_running) raise_alarm("Device reset - therapy interrupted");
    } else {
        S.procs[id].state = PS_RESTARTING;
        c->restart_at_ns = now;
        logev(LV_WARN, "%s %s - restarting it alone; rest of system unaffected", c->bin, how);
    }
    reconcile();
}

/* --------------------------------------------------------------- */
/* Child reaper: blocks in waitpid() and forwards exits as pulses   */
/* --------------------------------------------------------------- */
#define EXITQ 32
static struct { pid_t pid; int st; } exitq[EXITQ];
static unsigned exitq_head, exitq_tail;
static pthread_mutex_t exitq_lock = PTHREAD_MUTEX_INITIALIZER;

static void *reaper(void *arg)
{
    (void)arg;
    for (;;) {
        int st;
        pid_t p = waitpid(-1, &st, 0);
        if (p == -1) {
            struct timespec ts = { 0, 5 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            continue;
        }
        pthread_mutex_lock(&exitq_lock);
        exitq[exitq_head % EXITQ].pid = p;
        exitq[exitq_head % EXITQ].st = st;
        exitq_head++;
        pthread_mutex_unlock(&exitq_lock);
        MsgSendPulse(self_coid, SN_PRIO_SUPERVISOR, PC_CHILD_EXIT, p);
    }
    return NULL;
}

static void drain_exits(void)
{
    for (;;) {
        pthread_mutex_lock(&exitq_lock);
        if (exitq_tail == exitq_head) { pthread_mutex_unlock(&exitq_lock); return; }
        pid_t p = exitq[exitq_tail % EXITQ].pid;
        int st = exitq[exitq_tail % EXITQ].st;
        exitq_tail++;
        pthread_mutex_unlock(&exitq_lock);
        on_child_exit(p, st);
    }
}

/* --------------------------------------------------------------- */
/* Pulses from components                                          */
/* --------------------------------------------------------------- */
static void on_ready(int id)
{
    if (id < 0 || id >= P_COUNT) return;
    comp_t *c = &comps[id];
    uint64_t now = sn_now_ns();
    c->last_hb_ns = now;
    S.procs[id].state = PS_UP;
    if (c->exit_ns) {
        double ms = (double)(now - c->exit_ns) / 1e6;
        S.procs[id].last_recovery_ms = ms;
        c->exit_ns = 0;
        if (S.mode == MODE_MONOLITHIC)
            logev(LV_OK, "monolith back after reboot (%.0f ms without control)", ms);
        else
            logev(LV_OK, "%s recovered in %.1f ms (restart #%u)", c->bin, ms, S.procs[id].restarts);
    } else {
        publish();
    }
}

static void on_sensor_fault(int health)
{
    if (S.mode == MODE_MONOLITHIC) {
        logev(LV_WARN, "controller reports sensor %s - driver is in-process, cannot be reset alone",
              sn_sensor_health_name((uint32_t)health));
        return;
    }
    if (health == SH_DEAD) {
        logev(LV_WARN, "controller lost the flow sensor - riding through open-loop");
        return;   /* the reaper already handles the restart */
    }
    logev(LV_WARN, "controller reports sensor %s - resetting flowsensord",
          sn_sensor_health_name((uint32_t)health));
    if (comps[P_FLOWSENSORD].pid > 0) kill_comp(P_FLOWSENSORD, SIGKILL, 0);
}

static uint64_t degraded_at;

static void on_ctrl_state(int st)
{
    uint64_t now = sn_now_ns();
    switch (st) {
    case CS_DEGRADED:
        degraded_at = now;
        logev(LV_WARN, "control DEGRADED - holding flow open-loop (max %.0f s)",
              (double)CTL_RIDE_THROUGH_NS / 1e9);
        break;
    case CS_NORMAL:
        if (degraded_at)
            logev(LV_OK, "closed-loop control restored after %.0f ms", (double)(now - degraded_at) / 1e6);
        else
            logev(LV_INFO, "control NORMAL");
        degraded_at = 0;
        break;
    case CS_SAFE_STOP:
        raise_alarm("Flow sensor unavailable > 3 s - infusion safely stopped");
        break;
    default:
        break;
    }
}

static void on_tick(void)
{
    uint64_t now = sn_now_ns();
    for (int id = 0; id < P_COUNT; id++) {
        comp_t *c = &comps[id];
        if (!c->heartbeats || c->pid <= 0 || S.procs[id].state != PS_UP) continue;
        if (now - S.procs[id].started_ns < STARTUP_GRACE_NS) continue;
        if (now - c->last_hb_ns > SN_HB_TIMEOUT_NS) {
            logev(LV_WARN, "%s missed heartbeats for %.0f ms (frozen) - killing it",
                  c->bin, (double)(now - c->last_hb_ns) / 1e6);
            c->last_hb_ns = now;
            kill_comp(id, SIGKILL, 0);
        }
    }
    reconcile();
}

/* --------------------------------------------------------------- */
/* Commands (MsgSend from the gateway or faultctl)                 */
/* --------------------------------------------------------------- */
static void accrue_prescribed(uint64_t now)
{
    if (S.therapy_running)
        S.presc_vol0 += S.setpoint_mlh * (double)(now - S.presc_t0_ns) / 1e9 / 3600.0;
    S.presc_t0_ns = now;
}

static int handle_cmd(const sn_cmd_msg_t *m, sn_cmd_reply_t *r)
{
    uint64_t now = sn_now_ns();
    switch (m->cmd) {
    case CMD_START:
        if (!(m->arg_d > 0.0 && m->arg_d <= SN_RATE_MAX_MLH)) {
            snprintf(r->text, sizeof(r->text), "rate must be in (0, %.0f] mL/h", SN_RATE_MAX_MLH);
            return EINVAL;
        }
        if (S.alarm) { snprintf(r->text, sizeof(r->text), "acknowledge the alarm first"); return EBUSY; }
        S.therapy_epoch++;
        S.therapy_running = 1;
        S.setpoint_mlh = m->arg_d;
        S.presc_vol0 = 0.0;
        S.presc_t0_ns = now;
        S.therapy_start_ns = now;
        S.true_vol_at_start = true_volume_now();
        logev(LV_INFO, "therapy started at %.1f mL/h", m->arg_d);
        break;
    case CMD_STOP:
        accrue_prescribed(now);
        S.therapy_running = 0;
        logev(LV_INFO, "therapy stopped");
        break;
    case CMD_SET_RATE:
        if (!(m->arg_d > 0.0 && m->arg_d <= SN_RATE_MAX_MLH)) {
            snprintf(r->text, sizeof(r->text), "rate must be in (0, %.0f] mL/h", SN_RATE_MAX_MLH);
            return EINVAL;
        }
        accrue_prescribed(now);
        S.setpoint_mlh = m->arg_d;
        logev(LV_INFO, "rate changed to %.1f mL/h", m->arg_d);
        break;
    case CMD_ACK_ALARM:
        S.alarm = 0;
        S.alarm_text[0] = 0;
        for (int id = 0; id < P_COUNT; id++)
            if (S.procs[id].state == PS_FAILED) { S.procs[id].state = PS_DOWN; comps[id].window_restarts = 0; }
        logev(LV_INFO, "alarm acknowledged");
        break;
    case CMD_SET_PI:
        if (S.pi_enabled != (m->arg_u ? 1u : 0u)) {
            S.pi_enabled = m->arg_u ? 1 : 0;
            logev(S.pi_enabled ? LV_INFO : LV_WARN,
                  "priority inheritance %s on the sensor driver - restarting flowsensord",
                  S.pi_enabled ? "ENABLED" : "DISABLED (fixed-priority channel)");
            if (S.mode == MODE_ISOLATED) kill_comp(P_FLOWSENSORD, SIGKILL, 1);
        }
        break;
    case CMD_SET_MODE: {
        uint32_t mode = m->arg_u ? MODE_MONOLITHIC : MODE_ISOLATED;
        if (mode != S.mode) {
            S.mode = mode;
            logev(LV_INFO, "switching architecture to %s",
                  mode == MODE_MONOLITHIC ? "MONOLITHIC (one process)" : "ISOLATED (process per component)");
            for (int id = 0; id < P_COUNT; id++) {
                if (in_mode(id) && S.procs[id].state != PS_UP) S.procs[id].state = PS_DOWN;
                if (in_mode(id)) { comps[id].window_restarts = 0; comps[id].exit_ns = 0; }
            }
        }
        break;
    }
    case CMD_KILL_COMPONENT: {
        uint32_t id = m->arg_u & 0xff, sig = m->arg_u >> 8;
        if (id >= P_COUNT || !in_mode((int)id) || comps[id].pid <= 0) {
            snprintf(r->text, sizeof(r->text), "component not running");
            return ESRCH;
        }
        if (sig != SIGSEGV && sig != SIGSTOP) { snprintf(r->text, sizeof(r->text), "signal not allowed"); return EINVAL; }
        logev(LV_WARN, "fault injection: %s %s", sig == SIGSEGV ? "crashing" : "freezing", comps[id].bin);
        kill_comp((int)id, (int)sig, 0);
        break;
    }
    default:
        snprintf(r->text, sizeof(r->text), "unknown command");
        return ENOSYS;
    }
    publish();
    reconcile();
    snprintf(r->text, sizeof(r->text), "ok");
    return EOK;
}

/* --------------------------------------------------------------- */
static void on_signal(int sig)
{
    (void)sig;
    for (int id = 0; id < P_COUNT; id++)
        if (comps[id].pid > 0) kill(comps[id].pid, SIGKILL);
    if (world) {   /* leave the motor stopped */
        int fd = open(SN_PATH_PUMP, O_RDWR);
        if (fd >= 0) { devctl(fd, DCMD_SN_PUMP_SAFE, NULL, 0, NULL); close(fd); }
    }
    _exit(0);
}

static void init_shm(int mode, double reboot_s)
{
    shm_unlink(SN_SHM_WORLD);
    shm_unlink(SN_SHM_STATUS);
    world = sn_map_shm(SN_SHM_WORLD, sizeof(sn_world_t), 1);
    status = sn_map_shm(SN_SHM_STATUS, sizeof(sn_status_t), 1);
    if (!world || !status) {
        perror("shared memory");
        exit(EXIT_FAILURE);
    }
    memset(world, 0, sizeof(*world));
    memset(status, 0, sizeof(*status));
    uint64_t now = sn_now_ns();
    plant_reset(&world->d, now);

    memset(&S, 0, sizeof(S));
    S.mode = (uint32_t)mode;
    S.pi_enabled = 1;
    S.boot_ns = now;
    S.reboot_delay_ns = (uint64_t)(reboot_s * 1e9);
    for (int id = 0; id < P_COUNT; id++) {
        S.procs[id].prio = (uint32_t)comps[id].prio;
        S.procs[id].state = PS_DOWN;
    }
    status->sup = S;
    atomic_thread_fence(memory_order_release);
    world->version = status->version = SN_VERSION;
    world->magic = status->magic = SN_MAGIC;   /* published last: readers check it */
}

int main(int argc, char **argv)
{
    int mode = MODE_ISOLATED, opt;
    double reboot_s = 15.0;
    snprintf(bindir, sizeof(bindir), "%s", dirname(strdup(argv[0])));

    while ((opt = getopt(argc, argv, "m:r:b:")) != -1) {
        switch (opt) {
        case 'm': mode = strcmp(optarg, "monolithic") == 0 ? MODE_MONOLITHIC : MODE_ISOLATED; break;
        case 'r': reboot_s = atof(optarg); if (reboot_s < 0) reboot_s = 0; break;
        case 'b': snprintf(bindir, sizeof(bindir), "%s", optarg); break;
        default:
            fprintf(stderr, "usage: %s [-m isolated|monolithic] [-r reboot_s] [-b bindir]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }

    sn_set_prio(SN_PRIO_SUPERVISOR);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    init_shm(mode, reboot_s);

    name_attach_t *att = name_attach(NULL, SN_SUP_NAME, 0);
    if (!att) {
        perror("name_attach (is another supervisor running?)");
        return EXIT_FAILURE;
    }
    self_coid = ConnectAttach(0, 0, att->chid, _NTO_SIDE_CHANNEL, 0);

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, self_coid, SN_PRIO_SUPERVISOR, PC_SUP_TICK, 0);
    timer_t tid;
    timer_create(CLOCK_MONOTONIC, &ev, &tid);
    struct itimerspec its = { { 0, (long)SN_SUP_TICK_NS }, { 0, (long)SN_SUP_TICK_NS } };
    timer_settime(tid, 0, &its, NULL);

    pthread_t th;
    pthread_create(&th, NULL, reaper, NULL);

    logev(LV_INFO, "Sentinel supervisor up - %s architecture, binaries in %s",
          mode == MODE_MONOLITHIC ? "MONOLITHIC" : "ISOLATED", bindir);
    reconcile();

    union {
        struct _pulse pulse;
        struct _io_connect connect;
        uint16_t type;
        sn_cmd_msg_t cmd;
    } msg;

    for (;;) {
        int rcvid = MsgReceive(att->chid, &msg, sizeof(msg), NULL);
        if (rcvid == -1) continue;
        if (rcvid == 0) {
            switch (msg.pulse.code) {
            case _PULSE_CODE_DISCONNECT: ConnectDetach(msg.pulse.scoid); break;
            case _PULSE_CODE_UNBLOCK:    break;
            case PC_SUP_TICK:     on_tick(); break;
            case PC_CHILD_EXIT:   drain_exits(); break;
            case PC_READY:        on_ready(msg.pulse.value.sival_int); break;
            case PC_HEARTBEAT: {
                int id = msg.pulse.value.sival_int;
                if (id >= 0 && id < P_COUNT) comps[id].last_hb_ns = sn_now_ns();
                break;
            }
            case PC_SENSOR_FAULT: on_sensor_fault(msg.pulse.value.sival_int); break;
            case PC_CTRL_STATE:   on_ctrl_state(msg.pulse.value.sival_int); break;
            case PC_PUMP_FAULT:   logev(LV_WARN, "controller could not reach the pump driver"); break;
            default: break;
            }
            continue;
        }
        if (msg.type == _IO_CONNECT) {          /* name_open() from a client */
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type == SN_MSG_CMD) {
            sn_cmd_reply_t r;
            memset(&r, 0, sizeof(r));
            r.status = handle_cmd(&msg.cmd, &r);
            MsgReply(rcvid, EOK, &r, sizeof(r));
            continue;
        }
        MsgError(rcvid, ENOSYS);
    }
}
