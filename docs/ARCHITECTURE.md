# Sentinel architecture

## Design goal

Keep a 100 Hz closed-loop infusion controller delivering the prescribed dose through
any single software fault in a driver, the control process or a co-located workload.
Where that is impossible, reach a safe state and alarm within a bounded time.

## Criticality and priorities

| Component | Priority | Criticality | Restart effect |
|---|---|---|---|
| supervisor | 60 | root of trust | system stops (motor watchdog stops the pump within 500 ms) |
| controller | 50 | safety-critical | warm restart from checkpoint, then re-validates the sensor |
| flowsensord | 10 base, inherits 50 while serving the controller | driver | ride-through open-loop for ≤ 3 s |
| pumpd | 10 base, inherits 50 | driver | motor reset to 0, re-commanded next cycle |
| gateway | 20 | non-critical, untrusted | dashboard reconnects |
| hog (on demand) | 15 | best-effort load | - |

The drivers deliberately run at a *low* base priority. QNX message passing makes the
receiving thread inherit the client's priority, so a driver does high-priority work
only while it is serving the high-priority controller. That makes the system robust to
best-effort load (the hog at priority 15) without making drivers privileged.

Disabling inheritance with `_NTO_CHF_FIXED_PRIORITY` makes the same load starve the
sensor driver. The controller's bounded calls then time out, which is classic priority
inversion. The demo toggles this live.

## The control period, step by step

1. A kernel timer delivers a pulse every 10 ms (`SIGEV_PULSE_INIT` + `timer_settime`
   with an absolute start time). The controller measures its wake-up latency against the
   ideal release time.
2. It reads therapy parameters from the supervisor's status section (a lock-free
   seqlock read).
3. **Sense:** `devctl(DCMD_SN_FLOW_GET)` to `/dev/sentinel/flow`, preceded by
   `TimerTimeout(_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, 2 ms)`. Outcomes:
   - OK
   - `ETIMEDOUT`: driver hung or starved
   - any other error: driver gone
4. **Judge** ([control.c](../target/common/control.c)): range check, spike check against
   the filtered estimate, and a stuck-value detector. Three consecutive bad samples, or
   any timeout or loss, put the loop in **DEGRADED**: it holds the flow open-loop
   (feed-forward plus the learned integral correction) and reports the reason to the
   supervisor in a pulse. Five consecutive good samples restore **NORMAL**. More than
   3 s in DEGRADED leads to **SAFE_STOP**: motor off, alarm latched until a clinician
   acknowledges and restarts.
5. **Actuate:** `devctl(DCMD_SN_PUMP_SET)` to `/dev/sentinel/pump`, also bounded. Every
   command kicks the motor's hardware watchdog.
6. Publish state and a checkpoint to shared memory. Every 10th cycle, send a heartbeat
   pulse.

The controller never calls `open()` or `close()` on a driver. Both can block on a
misbehaving server. Two helper threads do that work and hand file descriptors over
atomically.

## Supervisor

- Spawns components with `posix_spawn`. A reaper thread blocks in `waitpid()` and turns
  each exit into a pulse, so exits are handled in the supervisor's single-threaded
  message loop.
- **Restart policy:** restart immediately, with a budget of 20 restarts per 60 s per
  component. If the budget is exhausted, the supervisor stops the pump and raises an
  alarm.
- **Hang detection:** controller heartbeats (300 ms timeout), and fault reports from the
  controller (a timeout, stuck value or implausible value leads to `SIGKILL` and a
  restart of the sensor driver).
- **Recovery time:** measured from the moment the exit is detected to the restarted
  component's `PC_READY` pulse, then logged and shown on the dashboard.
- **Therapy authority:** the supervisor is the only writer of setpoints. It validates
  every request and keeps the prescribed-volume ledger used to score dose accuracy.

## Shared memory

Each section of shared memory has exactly one writer:

| Section | Writer | Readers |
|---|---|---|
| `world` (simulated fluid line) | pump driver | sensor driver, gateway |
| `status.sup` | supervisor | controller, gateway, faultctl |
| `status.ctrl` | controller | gateway, controller after a restart |
| `status.sensor`, `status.pump` | each driver | gateway |

- **Sequence locks:** readers never block a writer.
- **Dead writers:** if a writer dies mid-update, the counter stays odd. Readers give up
  after a bounded number of retries, and the next instance of that writer repairs the
  counter (`sl_repair`).

## The physical model

[plant.c](../target/common/plant.c) evaluates the fluid line analytically between
breakpoints, so delivered volume is exact however often anyone samples it:

- Steady-state flow = duty × 500 mL/h × line efficiency.
- Line efficiency changes every 4 s within 0.82–1.04, modelling back-pressure and
  syringe friction. This is why closed-loop control matters.
- Flow follows a first-order response with τ = 0.3 s.
- The motor's hardware watchdog stops it 500 ms after the last command, so a dead
  driver is dangerous only for a bounded time.

## Monolithic contrast build

[monolith.c](../target/monolith/monolith.c) links the same driver modules and the same
control law into one process. Its sensor read is a plain function call, which cannot be
bounded. Any fault kills or freezes everything, and the supervisor emulates a watchdog
reboot (default 15 s). Dashboard buttons drive both builds through identical interfaces.

## Testing

- `make -C target test`: host unit tests of the physics and control logic. The checks
  cover:
  - closed-loop accuracy against a drifting line
  - ride-through of a driver outage
  - SAFE_STOP after 3 s, and that it stays latched
  - stuck, spike and garbage detection
  - setpoint tracking
- `node --test test/server.test.js` in `host/dashboard`: command allow-list, path
  traversal, CSRF guard, token authentication, and the end-to-end relay against a
  protocol fixture.
- On target: a scripted fault campaign (see `docs/DEMO.md`).
