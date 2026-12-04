/*
 * gateway - telemetry and command bridge between the QNX target and the
 * host dashboard. Lowest-criticality component in the system:
 *
 *  - runs below the controller; nothing safety-related ever waits on it
 *  - only READS shared status; therapy changes are REQUESTS to the
 *    supervisor, which validates them (the gateway is treated as untrusted)
 *  - fault injection into drivers happens on worker threads, so a hung
 *    driver can never freeze telemetry
 *  - clients must authenticate with a shared token before anything else
 *
 * Protocol: newline-delimited text commands in, newline-delimited JSON out.
 *
 *   gateway [-P port] [-k token] [-b bindir] [-p prio]
 *
 * SPDX-License-Identifier: MIT
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include "sim.h"

extern char **environ;

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0   /* SIGPIPE is ignored anyway */
#endif

#define MAX_CLIENTS   4
#define FRAME_NS      50000000ULL      /* 20 Hz telemetry */
#define LINE_MAX_LEN  256

typedef struct {
    int      fd;
    int      authed;
    uint32_t next_event;
    char     inbuf[LINE_MAX_LEN];
    size_t   inlen;
    pthread_mutex_t wlock;
} client_t;

static client_t clients[MAX_CLIENTS];
static sn_status_t *status;
static sn_world_t *world;
static char token[128] = "";
static char bindir[PATH_MAX];

static pid_t hog_pid;
static uint64_t hog_end_ns;
static int hog_prio = SN_PRIO_HOG_DEFAULT;

/* therapy-interruption accounting (true flow < 50 % of prescription) */
static uint32_t interrupt_epoch;
static double interrupted_s;
static uint64_t last_frame_ns;

/* ------------------------------------------------------------------ */
static void send_line(client_t *c, const char *s, size_t n)
{
    pthread_mutex_lock(&c->wlock);
    if (c->fd >= 0) {
        size_t off = 0;
        while (off < n) {
            ssize_t w = send(c->fd, s + off, n - off, MSG_NOSIGNAL);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
    pthread_mutex_unlock(&c->wlock);
}

static void ack(client_t *c, int ok, const char *cmd, const char *fmt, ...)
{
    char msg[160], out[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    /* inputs are validated tokens; strip quotes defensively anyway */
    for (char *p = msg; *p; p++) if (*p == '"' || *p == '\\') *p = '\'';
    char safe_cmd[64];
    snprintf(safe_cmd, sizeof(safe_cmd), "%s", cmd);
    for (char *p = safe_cmd; *p; p++) if (*p == '"' || *p == '\\' || (unsigned char)*p < 32) *p = '?';
    int n = snprintf(out, sizeof(out), "{\"type\":\"ack\",\"ok\":%s,\"cmd\":\"%s\",\"msg\":\"%s\"}\n",
                     ok ? "true" : "false", safe_cmd, msg);
    send_line(c, out, (size_t)n);
}

/* ------------------------------------------------------------------ */
/* Supervisor requests                                                */
/* ------------------------------------------------------------------ */
static int sup_request(uint16_t cmd, uint32_t arg_u, double arg_d, char *text, size_t tlen)
{
    static int coid = -1;
    if (coid == -1) coid = name_open(SN_SUP_NAME, 0);
    if (coid == -1) { snprintf(text, tlen, "supervisor not running"); return ESRCH; }

    sn_cmd_msg_t m = { SN_MSG_CMD, cmd, arg_u, arg_d };
    sn_cmd_reply_t r;
    memset(&r, 0, sizeof(r));
    uint64_t timeout = 500000000ULL;
    TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &timeout, NULL);
    if (MsgSend(coid, &m, sizeof(m), &r, sizeof(r)) == -1) {
        int e = errno;
        name_close(coid);
        coid = -1;
        snprintf(text, tlen, "supervisor request failed: %s", strerror(e));
        return e;
    }
    snprintf(text, tlen, "%s", r.text);
    return r.status;
}

/* ------------------------------------------------------------------ */
/* Driver fault injection on worker threads                           */
/* ------------------------------------------------------------------ */
typedef struct {
    client_t *c;
    char      path[64];
    uint32_t  mode;
    char      cmd[64];
} fault_job_t;

static void *fault_worker(void *arg)
{
    fault_job_t *j = arg;
    int fd = open(j->path, O_RDWR);
    if (fd < 0) {
        ack(j->c, 0, j->cmd, "%s not available: %s", j->path, strerror(errno));
    } else {
        sn_fault_t f = { j->mode };
        int rc = devctl(fd, DCMD_SN_FAULT, &f, sizeof(f), NULL);
        close(fd);
        if (rc == EOK) ack(j->c, 1, j->cmd, "fault injected");
        else ack(j->c, 0, j->cmd, "devctl failed: %s", strerror(rc));
    }
    free(j);
    return NULL;
}

static void inject_driver_fault(client_t *c, const char *cmd, const char *path, uint32_t mode)
{
    fault_job_t *j = calloc(1, sizeof(*j));
    if (!j) { ack(c, 0, cmd, "out of memory"); return; }
    j->c = c;
    j->mode = mode;
    snprintf(j->path, sizeof(j->path), "%s", path);
    snprintf(j->cmd, sizeof(j->cmd), "%s", cmd);
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &a, fault_worker, j) != 0) { free(j); ack(c, 0, cmd, "cannot start worker"); }
    pthread_attr_destroy(&a);
}

/* ------------------------------------------------------------------ */
/* CPU hog (best-effort load)                                         */
/* ------------------------------------------------------------------ */
static void hog_stop(void)
{
    if (hog_pid > 0) { kill(hog_pid, SIGKILL); waitpid(hog_pid, NULL, 0); }
    hog_pid = 0;
    hog_end_ns = 0;
}

static int hog_start(int secs, char *err, size_t elen)
{
    hog_stop();
    char path[PATH_MAX], p[16], t[16];
    snprintf(path, sizeof(path), "%s/hog", bindir);
    snprintf(p, sizeof(p), "%d", hog_prio);
    snprintf(t, sizeof(t), "%d", secs);
    char *argv[] = { "hog", "-p", p, "-t", t, NULL };
    int rc = posix_spawn(&hog_pid, path, NULL, NULL, argv, environ);
    if (rc != 0) { hog_pid = 0; snprintf(err, elen, "spawn %s: %s", path, strerror(rc)); return rc; }
    hog_end_ns = sn_now_ns() + (uint64_t)secs * 1000000000ULL;
    return 0;
}

static void hog_reap(void)
{
    if (hog_pid > 0 && waitpid(hog_pid, NULL, WNOHANG) == hog_pid) { hog_pid = 0; hog_end_ns = 0; }
}

/* ------------------------------------------------------------------ */
/* Command parsing                                                    */
/* ------------------------------------------------------------------ */
static int parse_rate(const char *s, double *out)
{
    char *end;
    double v = strtod(s, &end);
    if (end == s || *end != '\0') return -1;
    *out = v;
    return 0;
}

static void handle_command(client_t *c, char *line)
{
    char text[128];
    char cmdcopy[64];
    snprintf(cmdcopy, sizeof(cmdcopy), "%s", line);
    char *save = NULL;
    char *verb = strtok_r(line, " \t", &save);
    char *a1 = strtok_r(NULL, " \t", &save);
    char *a2 = strtok_r(NULL, " \t", &save);
    if (!verb) return;

    if (!c->authed) {
        if (strcmp(verb, "auth") == 0 && a1 && strcmp(a1, token) == 0) {
            c->authed = 1;
            /* replay recent history to the new client */
            sn_sup_data_t sup;
            sl_read(&status->sup_seq, &sup, &status->sup, sizeof(sup));
            c->next_event = sup.ev_next_id > SN_EVENTS ? sup.ev_next_id - SN_EVENTS : 0;
            ack(c, 1, "auth", "welcome");
        } else {
            ack(c, 0, "auth", "authentication required");
            shutdown(c->fd, SHUT_RDWR);
        }
        return;
    }

    sn_status_t *st = status;
    int rc;
    double rate;

    if (strcmp(verb, "start") == 0 || strcmp(verb, "rate") == 0) {
        if (!a1 || parse_rate(a1, &rate) != 0) { ack(c, 0, cmdcopy, "usage: %s <mL/h>", verb); return; }
        rc = sup_request(strcmp(verb, "start") == 0 ? CMD_START : CMD_SET_RATE, 0, rate, text, sizeof(text));
        ack(c, rc == EOK, cmdcopy, "%s", text);
    } else if (strcmp(verb, "stop") == 0) {
        rc = sup_request(CMD_STOP, 0, 0, text, sizeof(text));
        ack(c, rc == EOK, cmdcopy, "%s", text);
    } else if (strcmp(verb, "ack") == 0) {
        rc = sup_request(CMD_ACK_ALARM, 0, 0, text, sizeof(text));
        ack(c, rc == EOK, cmdcopy, "%s", text);
    } else if (strcmp(verb, "pi") == 0 && a1) {
        rc = sup_request(CMD_SET_PI, strcmp(a1, "on") == 0, 0, text, sizeof(text));
        ack(c, rc == EOK, cmdcopy, "%s", text);
    } else if (strcmp(verb, "mode") == 0 && a1) {
        rc = sup_request(CMD_SET_MODE, strcmp(a1, "monolithic") == 0, 0, text, sizeof(text));
        ack(c, rc == EOK, cmdcopy, "%s", text);
    } else if (strcmp(verb, "fault") == 0 && a1 && a2) {
        if (strcmp(a1, "sensor") == 0) {
            uint32_t m;
            if      (strcmp(a2, "crash") == 0) m = SF_CRASH;
            else if (strcmp(a2, "hang") == 0)  m = SF_HANG;
            else if (strcmp(a2, "stuck") == 0) m = SF_STUCK;
            else if (strcmp(a2, "noise") == 0) m = SF_NOISE;
            else if (strcmp(a2, "clear") == 0) m = SF_NONE;
            else { ack(c, 0, cmdcopy, "unknown sensor fault"); return; }
            inject_driver_fault(c, cmdcopy, SN_PATH_FLOW, m);
        } else if (strcmp(a1, "pump") == 0 && strcmp(a2, "crash") == 0) {
            inject_driver_fault(c, cmdcopy, SN_PATH_PUMP, SF_CRASH);
        } else if (strcmp(a1, "controller") == 0) {
            sn_sup_data_t sup;
            sl_read(&st->sup_seq, &sup, &st->sup, sizeof(sup));
            uint32_t id = sup.mode == MODE_MONOLITHIC ? P_MONOLITH : P_CONTROLLER;
            uint32_t sig;
            if      (strcmp(a2, "crash") == 0)  sig = SIGSEGV;
            else if (strcmp(a2, "freeze") == 0) sig = SIGSTOP;
            else { ack(c, 0, cmdcopy, "unknown controller fault"); return; }
            rc = sup_request(CMD_KILL_COMPONENT, id | (sig << 8), 0, text, sizeof(text));
            ack(c, rc == EOK, cmdcopy, "%s", text);
        } else {
            ack(c, 0, cmdcopy, "unknown fault target");
        }
    } else if (strcmp(verb, "hog") == 0 && a1) {
        if (strcmp(a1, "off") == 0) { hog_stop(); ack(c, 1, cmdcopy, "load stopped"); return; }
        int secs = a2 ? atoi(a2) : 15;
        if (secs < 1 || secs > 120) { ack(c, 0, cmdcopy, "duration must be 1..120 s"); return; }
        rc = hog_start(secs, text, sizeof(text));
        if (rc == 0) ack(c, 1, cmdcopy, "CPU load on every core at priority %d for %d s", hog_prio, secs);
        else ack(c, 0, cmdcopy, "%s", text);
    } else {
        ack(c, 0, cmdcopy, "unknown command");
    }
}

/* ------------------------------------------------------------------ */
/* Telemetry                                                          */
/* ------------------------------------------------------------------ */
static int append(char *buf, size_t cap, size_t *len, const char *fmt, ...)
{
    if (*len >= cap) return -1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, cap - *len, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *len) { *len = cap; return -1; }
    *len += (size_t)n;
    return 0;
}

static void json_str(char *dst, size_t cap, const char *src)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 2 < cap; i++) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '"' || ch == '\\') { dst[j++] = '\\'; dst[j++] = (char)ch; }
        else if (ch >= 32) dst[j++] = (char)ch;
    }
    dst[j] = 0;
}

static void send_frames(void)
{
    sn_sup_data_t sup;
    sn_ctrl_data_t ctl;
    sn_sensor_data_t sen;
    sn_pump_data_t pmp;
    sn_world_data_t w;
    sl_read(&status->sup_seq, &sup, &status->sup, sizeof(sup));
    sl_read(&status->ctrl_seq, &ctl, &status->ctrl, sizeof(ctl));
    sl_read(&status->sensor_seq, &sen, &status->sensor, sizeof(sen));
    sl_read(&status->pump_seq, &pmp, &status->pump, sizeof(pmp));
    sl_read(&world->seq, &w, &world->d, sizeof(w));

    uint64_t now = sn_now_ns();
    double flow, vol;
    plant_eval(&w, now, &flow, &vol);

    double delivered = sup.therapy_start_ns ? vol - sup.true_vol_at_start : 0.0;
    double prescribed = sup.presc_vol0;
    if (sup.therapy_running)
        prescribed += sup.setpoint_mlh * (double)(now - sup.presc_t0_ns) / 1e9 / 3600.0;

    if (sup.therapy_epoch != interrupt_epoch) { interrupt_epoch = sup.therapy_epoch; interrupted_s = 0; }
    if (last_frame_ns && sup.therapy_running && flow < 0.5 * sup.setpoint_mlh)
        interrupted_s += (double)(now - last_frame_ns) / 1e9;
    last_frame_ns = now;

    static char buf[24576];
    size_t len = 0;
    char alarm[160];
    json_str(alarm, sizeof(alarm), sup.alarm_text);

    append(buf, sizeof(buf), &len,
        "{\"type\":\"telemetry\",\"t\":%.3f,\"mode\":\"%s\",\"pi\":%u,\"reboot_s\":%.1f,"
        "\"therapy\":{\"running\":%u,\"epoch\":%u,\"sp\":%.2f,\"alarm\":%u,\"alarm_text\":\"%s\","
        "\"elapsed\":%.2f},",
        (double)(now - sup.boot_ns) / 1e9,
        sup.mode == MODE_MONOLITHIC ? "monolithic" : "isolated", sup.pi_enabled,
        (double)sup.reboot_delay_ns / 1e9,
        sup.therapy_running, sup.therapy_epoch, sup.setpoint_mlh, sup.alarm, alarm,
        sup.therapy_start_ns ? (double)(now - sup.therapy_start_ns) / 1e9 : 0.0);

    double ctl_age_ms = ctl.updated_ns ? (double)(now - ctl.updated_ns) / 1e6 : -1.0;
    append(buf, sizeof(buf), &len,
        "\"ctrl\":{\"pid\":%d,\"state\":\"%s\",\"sensor\":\"%s\",\"meas\":%.2f,\"filt\":%.2f,"
        "\"u\":%.4f,\"cycles\":%llu,\"misses\":%llu,\"timeouts\":%llu,\"errors\":%llu,"
        "\"rejected\":%llu,\"lat_last\":%u,\"lat_max\":%u,\"age_ms\":%.1f,\"est_vol\":%.5f,\"hist\":[",
        ctl.pid, sn_ctrl_state_name(ctl.state), sn_sensor_health_name(ctl.sensor),
        ctl.meas, ctl.filt, ctl.u,
        (unsigned long long)ctl.cycles, (unsigned long long)ctl.deadline_misses,
        (unsigned long long)ctl.sensor_timeouts, (unsigned long long)ctl.sensor_errors,
        (unsigned long long)ctl.rejected_samples, ctl.lat_last_us, ctl.lat_max_us,
        ctl_age_ms, ctl.est_volume);
    for (int i = 0; i < SN_LAT_BUCKETS; i++)
        append(buf, sizeof(buf), &len, "%s%u", i ? "," : "", ctl.lat_hist[i]);

    append(buf, sizeof(buf), &len,
        "]},\"truth\":{\"flow\":%.2f,\"delivered\":%.5f,\"prescribed\":%.5f,\"motor\":%.4f,"
        "\"interrupted_s\":%.2f,\"wdt_tripped\":%u},"
        "\"sensor\":{\"fault\":%u,\"fixed_prio\":%u,\"samples\":%llu},"
        "\"pump\":{\"commands\":%llu,\"safe\":%u},"
        "\"hog\":{\"on\":%u,\"prio\":%d,\"left\":%.1f},\"procs\":[",
        flow, delivered, prescribed, w.u, interrupted_s,
        (w.u > 0 && now > w.last_cmd_ns + SN_HW_WDT_NS) ? 1u : 0u,
        sen.fault_mode, sen.fixed_priority, (unsigned long long)sen.samples,
        (unsigned long long)pmp.commands, pmp.safe_stopped,
        hog_pid > 0 ? 1u : 0u, hog_prio,
        hog_pid > 0 && hog_end_ns > now ? (double)(hog_end_ns - now) / 1e9 : 0.0);

    int first = 1;
    for (int id = 0; id < P_COUNT; id++) {
        int relevant = sup.mode == MODE_MONOLITHIC ? id == P_MONOLITH : id != P_MONOLITH;
        if (!relevant) continue;
        const sn_proc_info_t *p = &sup.procs[id];
        append(buf, sizeof(buf), &len,
            "%s{\"name\":\"%s\",\"pid\":%d,\"state\":\"%s\",\"restarts\":%u,\"prio\":%u,\"recovery_ms\":%.2f}",
            first ? "" : ",", sn_proc_name((uint32_t)id), p->pid, sn_proc_state_name(p->state),
            p->restarts, p->prio, p->last_recovery_ms);
        first = 0;
    }
    append(buf, sizeof(buf), &len, "],\"events\":[");
    size_t events_at = len;

    for (int i = 0; i < MAX_CLIENTS; i++) {
        client_t *c = &clients[i];
        if (c->fd < 0 || !c->authed) continue;
        len = events_at;
        uint32_t from = c->next_event;
        if (sup.ev_next_id - from > SN_EVENTS) from = sup.ev_next_id - SN_EVENTS;
        int f = 1;
        for (uint32_t id = from; id < sup.ev_next_id; id++) {
            const sn_event_t *e = &sup.events[id % SN_EVENTS];
            if (e->id != id) continue;
            char t[SN_EVENT_TEXT * 2];
            json_str(t, sizeof(t), e->text);
            static const char *lv[] = { "info", "warn", "crit", "ok" };
            append(buf, sizeof(buf), &len, "%s{\"id\":%u,\"t\":%.3f,\"level\":\"%s\",\"text\":\"%s\"}",
                   f ? "" : ",", e->id, (double)(e->t_ns - sup.boot_ns) / 1e9,
                   e->level < 4 ? lv[e->level] : "info", t);
            f = 0;
        }
        c->next_event = sup.ev_next_id;
        append(buf, sizeof(buf), &len, "]}\n");
        if (len < sizeof(buf)) send_line(c, buf, len);
    }
}

/* ------------------------------------------------------------------ */
static void close_client(client_t *c)
{
    pthread_mutex_lock(&c->wlock);
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->authed = 0;
    c->inlen = 0;
    pthread_mutex_unlock(&c->wlock);
}

static void on_readable(client_t *c)
{
    ssize_t n = recv(c->fd, c->inbuf + c->inlen, sizeof(c->inbuf) - 1 - c->inlen, 0);
    if (n <= 0) { close_client(c); return; }
    c->inlen += (size_t)n;
    c->inbuf[c->inlen] = 0;
    char *nl;
    while ((nl = memchr(c->inbuf, '\n', c->inlen)) != NULL) {
        *nl = 0;
        if (nl > c->inbuf && nl[-1] == '\r') nl[-1] = 0;
        handle_command(c, c->inbuf);
        if (c->fd < 0) return;
        size_t used = (size_t)(nl - c->inbuf) + 1;
        memmove(c->inbuf, nl + 1, c->inlen - used);
        c->inlen -= used;
        c->inbuf[c->inlen] = 0;
    }
    if (c->inlen >= sizeof(c->inbuf) - 1) close_client(c);   /* over-long line */
}

int main(int argc, char **argv)
{
    int port = SN_GW_PORT, prio = SN_PRIO_GATEWAY, opt;
    snprintf(bindir, sizeof(bindir), "%s", dirname(strdup(argv[0])));
    const char *envtok = getenv("SENTINEL_TOKEN");
    if (envtok) snprintf(token, sizeof(token), "%s", envtok);

    while ((opt = getopt(argc, argv, "P:k:b:p:h:")) != -1) {
        switch (opt) {
        case 'P': port = atoi(optarg); break;
        case 'k': snprintf(token, sizeof(token), "%s", optarg); break;
        case 'b': snprintf(bindir, sizeof(bindir), "%s", optarg); break;
        case 'p': prio = atoi(optarg); break;
        case 'h': hog_prio = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-P port] [-k token] [-b bindir] [-p prio] [-h hog_prio]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }
    if (strlen(token) < 8) {
        fprintf(stderr, "gateway: a token of at least 8 characters is required (-k or SENTINEL_TOKEN)\n");
        return EXIT_FAILURE;
    }
    sn_set_prio(prio);
    signal(SIGPIPE, SIG_IGN);

    world = sn_world_attach();
    status = sn_status_attach();
    if (!world || !status) return EXIT_FAILURE;

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == -1 || listen(lfd, 4) == -1) {
        perror("gateway: bind/listen");
        return EXIT_FAILURE;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        pthread_mutex_init(&clients[i].wlock, NULL);
    }
    fprintf(stderr, "gateway: listening on port %d (priority %d)\n", port, prio);

    uint64_t next_frame = sn_now_ns();
    for (;;) {
        struct pollfd pfd[MAX_CLIENTS + 1];
        int map[MAX_CLIENTS + 1], n = 0;
        pfd[n].fd = lfd; pfd[n].events = POLLIN; map[n++] = -1;
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].fd >= 0) { pfd[n].fd = clients[i].fd; pfd[n].events = POLLIN; map[n++] = i; }

        uint64_t now = sn_now_ns();
        int wait_ms = next_frame > now ? (int)((next_frame - now) / 1000000ULL) : 0;
        int r = poll(pfd, (nfds_t)n, wait_ms);
        if (r > 0) {
            for (int k = 0; k < n; k++) {
                if (!(pfd[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                if (map[k] == -1) {
                    int cfd = accept(lfd, NULL, NULL);
                    if (cfd < 0) continue;
                    int slot = -1;
                    for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].fd < 0) { slot = i; break; }
                    if (slot < 0) { close(cfd); continue; }
                    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                    clients[slot].fd = cfd;
                    clients[slot].authed = 0;
                    clients[slot].inlen = 0;
                } else {
                    on_readable(&clients[map[k]]);
                }
            }
        }
        now = sn_now_ns();
        if (now >= next_frame) {
            hog_reap();
            send_frames();
            next_frame += FRAME_NS;
            if (next_frame < now) next_frame = now + FRAME_NS;
        }
    }
}
