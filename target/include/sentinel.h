/*
 * sentinel.h - shared definitions for every Sentinel component.
 *
 * Sentinel is a fault-isolated infusion-pump controller reference design for
 * QNX 8.0. Each component is a separate process; they talk through QNX
 * synchronous message passing (resource managers + devctl), pulses, and
 * single-writer shared-memory status blocks protected by sequence locks.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef SENTINEL_H
#define SENTINEL_H

#include <stdint.h>
#include <stdatomic.h>
#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/iomsg.h>

#include "plant.h"
#include "control.h"

/* ------------------------------------------------------------------ */
/* Timing and priorities                                              */
/* ------------------------------------------------------------------ */
#define SN_CTRL_PERIOD_NS      10000000ULL   /* 100 Hz control loop          */
#define SN_IO_TIMEOUT_NS        2000000ULL   /* bound on any driver call     */
#define SN_HB_EVERY_CYCLES           10      /* heartbeat every 100 ms       */
#define SN_HB_TIMEOUT_NS      300000000ULL   /* supervisor declares a hang   */
#define SN_SUP_TICK_NS         50000000ULL   /* supervisor housekeeping      */

#define SN_PRIO_SUPERVISOR  60
#define SN_PRIO_CONTROLLER  50
#define SN_PRIO_GATEWAY     20
#define SN_PRIO_HOG_DEFAULT 15
#define SN_PRIO_DRIVER      10   /* deliberately low: priority inheritance */

#define SN_RATE_MAX_MLH   400.0   /* drug-library hard limit               */

/* Paths and names */
#define SN_SHM_WORLD   "/sentinel_world"
#define SN_SHM_STATUS  "/sentinel_status"
#define SN_PATH_FLOW   "/dev/sentinel/flow"
#define SN_PATH_PUMP   "/dev/sentinel/pump"
#define SN_SUP_NAME    "sentinel/supervisor"
#define SN_GW_PORT     9000

#define SN_MAGIC 0x534E544CU /* 'SNTL' */
#define SN_VERSION 1

/* ------------------------------------------------------------------ */
/* Sequence lock: one writer, many lock-free readers.                 */
/* A writer that dies mid-update leaves the counter odd; the next     */
/* writer instance repairs it with sl_repair().                       */
/* ------------------------------------------------------------------ */
typedef struct { _Atomic uint32_t v; } sn_seq_t;

static inline void sl_write_begin(sn_seq_t *s) {
    atomic_fetch_add_explicit(&s->v, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
}
static inline void sl_write_end(sn_seq_t *s) {
    atomic_thread_fence(memory_order_release);
    atomic_fetch_add_explicit(&s->v, 1, memory_order_relaxed);
}
static inline void sl_repair(sn_seq_t *s) {
    uint32_t v = atomic_load_explicit(&s->v, memory_order_relaxed);
    if (v & 1u) atomic_store_explicit(&s->v, v + 1u, memory_order_release);
}
/* Copy a seqlock-protected block. Returns 0 on a consistent copy, -1 if the
 * writer appears stuck (the copy is still returned, best effort). */
int sl_read(const sn_seq_t *s, void *dst, const void *src, unsigned len);

/* ------------------------------------------------------------------ */
/* World shared memory: the pump motor and fluid line.                */
/* Written only by the pump driver (or the monolith); read by the     */
/* flow sensor (which "measures" it) and by the gateway (ground truth).*/
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t magic, version;
    sn_seq_t seq;
    sn_world_data_t d;
} sn_world_t;

/* ------------------------------------------------------------------ */
/* Status shared memory: one section per writer.                      */
/* ------------------------------------------------------------------ */
/* enum sn_ctrl_state and enum sn_sensor_health live in control.h */
#define SN_LAT_BUCKETS 8
/* Wake-up latency histogram upper bounds in microseconds (last = overflow). */
#define SN_LAT_BOUNDS_US { 50, 100, 250, 500, 1000, 2000, 5000, 0 }

typedef struct {
    int32_t  pid;
    uint32_t state;           /* enum sn_ctrl_state                     */
    uint32_t sensor;          /* enum sn_sensor_health                  */
    uint32_t therapy_epoch;   /* epoch this state belongs to            */
    double   setpoint, meas, filt, u, integ;
    double   est_volume;      /* device's own estimate, mL              */
    uint64_t cycles, deadline_misses, sensor_timeouts, sensor_errors;
    uint64_t rejected_samples;
    uint32_t lat_last_us, lat_max_us;
    uint32_t lat_hist[SN_LAT_BUCKETS];
    uint64_t degraded_since_ns;
    uint64_t updated_ns;
} sn_ctrl_data_t;

enum sn_proc_id { P_PUMPD = 0, P_FLOWSENSORD, P_CONTROLLER, P_MONOLITH, P_COUNT };
enum sn_proc_state { PS_DOWN = 0, PS_STARTING, PS_UP, PS_RESTARTING, PS_FAILED, PS_REBOOTING };
enum sn_mode { MODE_ISOLATED = 0, MODE_MONOLITHIC = 1 };

typedef struct {
    int32_t  pid;
    uint32_t state;           /* enum sn_proc_state                     */
    uint32_t restarts;
    uint32_t prio;
    double   last_recovery_ms;/* exit detected -> component ready       */
    uint64_t started_ns;
} sn_proc_info_t;

#define SN_EVENTS 64
#define SN_EVENT_TEXT 112
enum sn_level { LV_INFO = 0, LV_WARN, LV_CRIT, LV_OK };
typedef struct {
    uint32_t id;
    uint32_t level;
    uint64_t t_ns;
    char     text[SN_EVENT_TEXT];
} sn_event_t;

typedef struct {
    uint32_t mode;            /* enum sn_mode                           */
    uint32_t pi_enabled;      /* sensor driver uses priority inheritance*/
    uint32_t therapy_running;
    uint32_t therapy_epoch;   /* bumped on every start                  */
    double   setpoint_mlh;
    uint32_t alarm;           /* latched until acknowledged             */
    char     alarm_text[64];
    /* prescribed volume bookkeeping */
    double   presc_vol0;      /* prescribed mL accumulated before presc_t0 */
    uint64_t presc_t0_ns;
    double   true_vol_at_start;
    uint64_t therapy_start_ns;
    uint64_t reboot_delay_ns; /* monolithic mode watchdog reboot time   */
    uint64_t boot_ns;
    sn_proc_info_t procs[P_COUNT];
    uint32_t ev_next_id;
    sn_event_t events[SN_EVENTS];
} sn_sup_data_t;

typedef struct {
    uint32_t fault_mode;      /* enum sn_sensor_fault                   */
    uint32_t fixed_priority;  /* 1 = priority inheritance disabled      */
    uint64_t samples;
    int32_t  pid;
} sn_sensor_data_t;

typedef struct {
    double   u_applied;
    uint64_t commands;
    int32_t  pid;
    uint32_t safe_stopped;
} sn_pump_data_t;

typedef struct {
    uint32_t magic, version;
    sn_seq_t ctrl_seq;   sn_ctrl_data_t   ctrl;    /* writer: controller/monolith */
    sn_seq_t sup_seq;    sn_sup_data_t    sup;     /* writer: supervisor          */
    sn_seq_t sensor_seq; sn_sensor_data_t sensor;  /* writer: flowsensord         */
    sn_seq_t pump_seq;   sn_pump_data_t   pump;    /* writer: pumpd               */
} sn_status_t;

/* ------------------------------------------------------------------ */
/* Driver devctl interface                                            */
/* ------------------------------------------------------------------ */
enum sn_sensor_fault { SF_NONE = 0, SF_CRASH, SF_HANG, SF_STUCK, SF_NOISE };

typedef struct {
    double   mlh;
    uint64_t t_ns;
    uint32_t seq;
    uint32_t flags;
} sn_flow_sample_t;

typedef struct { uint32_t mode; } sn_fault_t;
typedef struct { double u; } sn_pump_cmd_t;

#define DCMD_SN_FLOW_GET   __DIOF(_DCMD_MISC, 0x51, sn_flow_sample_t)
#define DCMD_SN_FAULT      __DIOT(_DCMD_MISC, 0x52, sn_fault_t)
#define DCMD_SN_PUMP_SET   __DIOTF(_DCMD_MISC, 0x53, sn_pump_cmd_t)
#define DCMD_SN_PUMP_SAFE  __DION(_DCMD_MISC, 0x54)

/* ------------------------------------------------------------------ */
/* Pulses to the supervisor                                           */
/* ------------------------------------------------------------------ */
#define PC_HEARTBEAT     (_PULSE_CODE_MINAVAIL + 1)  /* value: component id */
#define PC_READY         (_PULSE_CODE_MINAVAIL + 2)  /* value: component id */
#define PC_SENSOR_FAULT  (_PULSE_CODE_MINAVAIL + 3)  /* value: sn_sensor_health */
#define PC_CTRL_STATE    (_PULSE_CODE_MINAVAIL + 4)  /* value: new state */
#define PC_PUMP_FAULT    (_PULSE_CODE_MINAVAIL + 5)
#define PC_SUP_TICK      (_PULSE_CODE_MINAVAIL + 6)  /* supervisor-internal */
#define PC_CHILD_EXIT    (_PULSE_CODE_MINAVAIL + 7)  /* supervisor-internal */

/* ------------------------------------------------------------------ */
/* Commands to the supervisor (MsgSend). Only the supervisor may      */
/* change therapy parameters; it validates every request.             */
/* ------------------------------------------------------------------ */
#define SN_MSG_CMD (_IO_MAX + 1)
enum sn_cmd {
    CMD_START = 1, CMD_STOP, CMD_SET_RATE, CMD_ACK_ALARM,
    CMD_SET_PI, CMD_SET_MODE, CMD_KILL_COMPONENT
};
typedef struct {
    uint16_t type;     /* SN_MSG_CMD */
    uint16_t cmd;      /* enum sn_cmd */
    uint32_t arg_u;
    double   arg_d;
} sn_cmd_msg_t;
typedef struct {
    int32_t status;    /* 0 or errno */
    char    text[96];
} sn_cmd_reply_t;

/* ------------------------------------------------------------------ */
/* Common helpers (common/*.c)                                        */
/* ------------------------------------------------------------------ */
uint64_t sn_now_ns(void);
int      sn_set_prio(int prio);
void    *sn_map_shm(const char *name, unsigned size, int create);
const char *sn_ctrl_state_name(uint32_t s);
const char *sn_sensor_health_name(uint32_t s);
const char *sn_proc_state_name(uint32_t s);
const char *sn_proc_name(uint32_t id);

#endif /* SENTINEL_H */
