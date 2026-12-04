# Sentinel

**Kill the driver. The patient never notices.**

Sentinel is a fault-isolated infusion-pump controller for **QNX 8.0**. It uses the QNX
microkernel architecture so that a driver crash, a hung driver, a corrupt sensor or a
runaway workload costs **milliseconds of degraded operation instead of an interrupted
therapy**. The same code is also built as a single process, so you can watch the
difference live.

> Research and demonstration reference design. Not a medical device.

---

## Why this matters

Infusion pumps deliver drugs such as insulin, heparin, chemotherapy and sedatives at
precisely controlled rates. Software faults in these devices are a long-standing cause of
recalls. Many embedded devices still run their drivers and control logic in one address
space (a flat-memory RTOS, or drivers inside a monolithic kernel). In that design, one
bad pointer in a sensor driver takes the control loop down with it, and the only
recovery is a full reboot.

The QNX answer is architectural: drivers are ordinary processes, all communication
is message passing, and the kernel schedules strictly by priority. Sentinel turns that
answer into a concrete, measurable device:

| Fault injected | Monolithic build (same code, one process) | Sentinel on QNX (process per component) |
|---|---|---|
| Sensor driver dereferences NULL | Whole device dies → watchdog reboot → therapy interrupted, alarm | Driver restarted alone in milliseconds; control rides through open-loop; no interruption |
| Sensor driver hangs | Control loop blocks inside a function call; deadlines missed until reboot | Call is bounded by `TimerTimeout()`; loop never blocks; hung driver killed and restarted |
| Sensor reads stuck / implausible | Detected; cannot reset the in-process driver → safe stop after 3 s | Detected; driver reset; closed loop restored |
| Pump driver crashes | Device dies | Driver restarted; motor never loses more than a cycle of commands |
| Control loop crashes / freezes | Device dies | Heartbeat watchdog restarts it; **warm restart** resumes the same therapy from its checkpoint |
| Best-effort CPU load on every core | Not isolated by architecture | Priority scheduling + message-passing **priority inheritance** keep the 100 Hz loop on time |
| Priority inheritance switched **off** on the sensor channel | - | Live demonstration of priority inversion (the Mars Pathfinder bug) |

Every outcome above is shown live on the dashboard. The ground-truth patient flow comes
from a physics model that keeps running whatever the software does.

## What is QNX-specific here

The code lives under [target/](target/):

| QNX technology | Where | Why it matters here |
|---|---|---|
| **Resource managers** (`resmgr_attach`, `iofunc_*`) | [flow_driver.c](target/common/flow_driver.c), [pump_driver.c](target/common/pump_driver.c) | Drivers are user-space processes exposed at `/dev/sentinel/*`; `cat /dev/sentinel/flow` works |
| **Synchronous message passing** (`devctl`, `MsgSend`, `MsgReply`) | controller ↔ drivers, gateway → supervisor | All interaction is through the kernel, so faults stay contained |
| **Kernel timeouts on IPC** (`TimerTimeout` with `_NTO_TIMEOUT_SEND/REPLY`) | [controller.c](target/controller/controller.c) `bounded_devctl()` | A hung driver costs at most 2 ms of one cycle, never the loop |
| **Priority inheritance through message passing** | drivers run at priority 10 but serve the controller at 50 | Correct priorities without making drivers "important" |
| **`_NTO_CHF_FIXED_PRIORITY` channels** | [rm.c](target/common/rm.c) `sn_dispatch_create()` | Turns inheritance off on demand to show priority inversion |
| **Pulses** (`MsgSendPulse`, `SIGEV_PULSE_INIT` timers) | 100 Hz release, heartbeats, fault reports, child-exit events | Non-blocking notifications from critical code |
| **Name service** (`name_attach`, `name_open`) | [supervisor.c](target/supervisor/supervisor.c) | The supervisor's command channel |
| **POSIX spawn + priorities** | supervisor | Restart policy, restart budgets, mode switching |
| **Shared memory with seqlocks** | [sentinel.h](target/include/sentinel.h) | Telemetry never blocks the critical path; tolerates a writer dying mid-update |

## Architecture

```
                       ┌──────────────────────────── QNX 8.0 ────────────────────────────┐
                       │                                                                 │
   browser ◄─SSE── host dashboard ◄──TCP── gateway (prio 20, untrusted, read-only shm)     │
   (Windows/Linux)     (Node, 0 deps)      │  requests ──MsgSend──► supervisor (prio 60) │
                       │                   │                         spawns / restarts    │
                       │                   ▼                         validates therapy    │
                       │      status shm (seqlock per writer) ◄──── event log, alarms     │
                       │            ▲            ▲                          ▲ pulses       │
                       │            │            │                          │ (heartbeat, │
                       │     controller (prio 50, 100 Hz timer pulse) ──────┘  faults)    │
                       │       │ devctl + TimerTimeout(2 ms)   │ devctl + TimerTimeout     │
                       │       ▼                               ▼                          │
                       │  flowsensord (prio 10)          pumpd (prio 10)                   │
                       │  /dev/sentinel/flow             /dev/sentinel/pump                │
                       │       │ reads                         │ writes (kicks HW watchdog)│
                       │       └────────────► world shm ◄──────┘   (simulated fluid line)  │
                       └─────────────────────────────────────────────────────────────────┘
```

There is a fuller explanation in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Repository layout

```
target/            QNX 8.0 code (C11, qcc)
  include/         shared protocol, plant & control interfaces
  common/          plant model, control law, simulated hardware, resource-manager helpers, drivers
  supervisor/      root process: spawn, supervise, restart, validate therapy, event log
  controller/      100 Hz safety-critical loop
  flowsensord/     flow-sensor driver process
  pumpd/           pump-motor driver process
  monolith/        same code in one process (experimental control)
  gateway/         TCP telemetry/command bridge
  hog/             best-effort CPU load generator
  faultctl/        command-line control for a QNX shell
  tests/           host unit tests for plant physics and control logic
host/dashboard/    zero-dependency Node.js dashboard (+ tests)
scripts/           deploy (host) and start (target) scripts
docs/              architecture, demo script, submission material
```

## Build and run

### Requirements
- QNX SDP 8.0 with a free [QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere) non-commercial licence
- QNX 8.0 QEMU target image (`com.qnx.qnx800.quickstart.qemu`) on an Ubuntu 22.04/24.04 host (WSL2 works), or a Raspberry Pi 5
- Node.js ≥ 18 for the dashboard

### 1. Unit tests (any machine, no QNX needed)
```sh
make -C target test
```

### 2. Build for QNX
```sh
source ~/qnx800/qnxsdp-env.sh
make -C target                 # x86_64 for QEMU
make -C target ARCH=aarch64le  # Raspberry Pi 5
```

### 3. Boot the target and deploy
```sh
cd ~/qnx800/images/qemu/qemu && mkqnximage --run     # in its own terminal
scripts/deploy.sh                                     # builds, finds the VM IP, copies binaries
```

### 4. Start Sentinel on the target
```sh
ssh root@<target-ip>
SENTINEL_TOKEN=choose-a-long-token /data/sentinel/sentinel-start.sh
```

### 5. Start the dashboard on the host
```sh
cd host/dashboard
SENTINEL_TARGET=<target-ip>:9000 SENTINEL_TOKEN=choose-a-long-token node server.js
# open http://localhost:8080
```

### Without the dashboard
```sh
/data/sentinel/faultctl start 120
/data/sentinel/faultctl sensor crash
/data/sentinel/faultctl status
cat /dev/sentinel/flow
```

## Security model
- The gateway is treated as **untrusted**. It can only *request* therapy changes; the
  supervisor validates them (drug-library limit 400 mL/h, alarms must be acknowledged
  before restart).
- The gateway requires a shared token (8+ characters) before it accepts anything.
- The dashboard server accepts only allow-listed commands, rejects cross-origin posts,
  serves a strict Content-Security-Policy, and binds to `127.0.0.1` by default.
- Driver devices are `0664`: anyone can read a sample, and only a writer opened with write
  access can command the motor or inject faults.
- Fault injection is a test hook. A production build would compile it out.

## Honest limitations
- The fluid line, sensor and motor are **simulated** in shared memory, using a physical
  model (first-order flow dynamics, time-varying line efficiency, a motor hardware
  watchdog). The software architecture, IPC, scheduling and fault handling are real QNX.
- Under **QEMU**, timing includes virtualisation jitter. Latency numbers show behaviour,
  not certified real-time bounds. Deadline-miss counts are the meaningful metric, and a
  Raspberry Pi 5 build is supported for real hardware timing.
- The supervisor is the root of trust. In production it would itself be guarded by a
  hardware watchdog and QNX High Availability Manager-style mechanisms.
- The monolithic build's reboot time is a configurable simulation (default 15 s).
  Real device boot times vary.
- Not a medical device; it has not been validated against IEC 62304 or ISO 14971. The
  design follows their spirit (hazard → mitigation → evidence).

## Licence
MIT. See [LICENSE](LICENSE).
