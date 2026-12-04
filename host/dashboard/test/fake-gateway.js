/*
 * TEST FIXTURE - NOT THE REAL SYSTEM.
 *
 * Speaks the gateway's wire protocol with crude made-up dynamics so the
 * dashboard can be developed and tested without a QNX target. Nothing it
 * produces is used in the demo, the video or any reported number.
 *
 *   node test/fake-gateway.js [port] [token]
 * SPDX-License-Identifier: MIT
 */
'use strict';
const net = require('net');

const PORT = parseInt(process.argv[2] || '9100', 10);
const TOKEN = process.argv[3] || 'test-token-123';

function makeSim() {
  const s = {
    t: 0, mode: 'isolated', pi: 1, running: 0, sp: 0, epoch: 0, alarm: 0, alarmText: '',
    flow: 0, meas: 0, delivered: 0, prescribed: 0, interrupted: 0, ctrl: 'IDLE', sensor: 'OK',
    cycles: 0, misses: 0, eventId: 0, events: [], downUntil: 0, hogUntil: 0, degradedUntil: 0,
    procs: { pumpd: { pid: 101, state: 'up', restarts: 0, prio: 10, recovery_ms: 0 },
      flowsensord: { pid: 102, state: 'up', restarts: 0, prio: 10, recovery_ms: 0 },
      controller: { pid: 103, state: 'up', restarts: 0, prio: 50, recovery_ms: 0 },
      monolith: { pid: 0, state: 'down', restarts: 0, prio: 50, recovery_ms: 0 } },
  };
  s.log = (level, text) => s.events.push({ id: s.eventId++, t: s.t, level, text });
  s.log('info', 'FAKE GATEWAY (test fixture) up');
  return s;
}

function step(s, dt) {
  s.t += dt;
  s.cycles += Math.round(dt * 100);
  const down = s.t < s.downUntil;
  const target = s.running && !down && s.ctrl !== 'SAFE_STOP' ? s.sp : 0;
  s.flow += (target - s.flow) * Math.min(1, dt / 0.3);
  s.meas = s.flow + (Math.random() - 0.5) * 3;
  if (s.running) {
    s.delivered += (s.flow * dt) / 3600;
    s.prescribed += (s.sp * dt) / 3600;
    if (s.flow < 0.5 * s.sp) s.interrupted += dt;
  }
  if (s.ctrl === 'DEGRADED' && s.t > s.degradedUntil) { s.ctrl = 'NORMAL'; s.sensor = 'OK'; s.log('ok', 'closed-loop control restored'); }
  if (!down && s.mode === 'monolithic' && s.procs.monolith.state === 'rebooting') {
    s.procs.monolith.state = 'up'; s.procs.monolith.pid += 1; s.log('ok', 'monolith back after reboot');
  }
}

function frame(s, from) {
  const procs = Object.entries(s.procs)
    .filter(([n]) => (s.mode === 'monolithic' ? n === 'monolith' : n !== 'monolith'))
    .map(([name, p]) => ({ name, ...p }));
  return JSON.stringify({
    type: 'telemetry', t: s.t, mode: s.mode, pi: s.pi, reboot_s: 15,
    therapy: { running: s.running, epoch: s.epoch, sp: s.sp, alarm: s.alarm, alarm_text: s.alarmText, elapsed: s.t },
    ctrl: { pid: 103, state: s.running ? s.ctrl : 'IDLE', sensor: s.sensor, meas: s.meas, filt: s.flow, u: s.flow / 465,
      cycles: s.cycles, misses: s.misses, timeouts: 0, errors: 0, rejected: 0, lat_last: 40, lat_max: 180,
      age_ms: s.t < s.downUntil ? 5000 : 5, est_vol: s.delivered, hist: [s.cycles - 30, 20, 8, 2, 0, 0, 0, 0] },
    truth: { flow: s.flow, delivered: s.delivered, prescribed: s.prescribed, motor: s.flow / 465,
      interrupted_s: s.interrupted, wdt_tripped: 0 },
    sensor: { fault: 0, fixed_prio: s.pi ? 0 : 1, samples: s.cycles },
    pump: { commands: s.cycles, safe: 0 },
    hog: { on: s.t < s.hogUntil ? 1 : 0, prio: 15, left: Math.max(0, s.hogUntil - s.t) },
    procs,
    events: s.events.filter((e) => e.id >= from),
  });
}

function handle(s, line, reply) {
  const [verb, a1, a2] = line.trim().split(/\s+/);
  const ok = (msg) => reply({ type: 'ack', ok: true, cmd: line, msg });
  if (verb === 'start') { s.running = 1; s.sp = Number(a1); s.epoch++; s.ctrl = 'NORMAL'; s.delivered = 0; s.prescribed = 0; s.interrupted = 0; s.log('info', `therapy started at ${a1} mL/h`); return ok('ok'); }
  if (verb === 'rate') { s.sp = Number(a1); s.log('info', `rate changed to ${a1} mL/h`); return ok('ok'); }
  if (verb === 'stop') { s.running = 0; s.log('info', 'therapy stopped'); return ok('ok'); }
  if (verb === 'ack') { s.alarm = 0; s.alarmText = ''; return ok('ok'); }
  if (verb === 'pi') { s.pi = a1 === 'on' ? 1 : 0; return ok('ok'); }
  if (verb === 'mode') { s.mode = a1; s.log('info', `switching architecture to ${a1}`); return ok('ok'); }
  if (verb === 'hog') { s.hogUntil = a1 === 'off' ? 0 : s.t + 15; return ok('ok'); }
  if (verb === 'fault') {
    if (s.mode === 'monolithic' && (a2 === 'crash')) {
      s.downUntil = s.t + 15; s.procs.monolith.state = 'rebooting'; s.procs.monolith.restarts++;
      s.alarm = 1; s.alarmText = 'Device reset - therapy interrupted'; s.log('crit', 'monolith killed by signal 11 (SIGSEGV) - watchdog reboot');
    } else if (a1 === 'sensor') {
      const p = s.procs.flowsensord; p.restarts++; p.pid += 10; p.recovery_ms = 3 + Math.random() * 2;
      s.ctrl = 'DEGRADED'; s.sensor = 'DEAD'; s.degradedUntil = s.t + 0.1;
      s.log('warn', 'flowsensord killed by signal 11 (SIGSEGV) - restarting it alone');
      s.log('ok', `flowsensord recovered in ${p.recovery_ms.toFixed(1)} ms (restart #${p.restarts})`);
    }
    return ok('fault injected');
  }
  return reply({ type: 'ack', ok: false, cmd: line, msg: 'unknown command' });
}

function start(port = PORT, token = TOKEN) {
  const sim = makeSim();
  const server = net.createServer((sock) => {
    let authed = false, nextEvent = 0, buf = '';
    const send = (o) => sock.write(`${typeof o === 'string' ? o : JSON.stringify(o)}\n`);
    const timer = setInterval(() => {
      if (!authed) return;
      send(frame(sim, nextEvent));
      nextEvent = sim.eventId;
    }, 50);
    sock.on('data', (d) => {
      buf += d;
      let i;
      while ((i = buf.indexOf('\n')) >= 0) {
        const line = buf.slice(0, i).replace(/\r$/, '');
        buf = buf.slice(i + 1);
        if (!authed) {
          if (line === `auth ${token}`) { authed = true; send({ type: 'ack', ok: true, cmd: 'auth', msg: 'welcome' }); }
          else { send({ type: 'ack', ok: false, cmd: 'auth', msg: 'authentication required' }); sock.end(); }
        } else handle(sim, line, send);
      }
    });
    sock.on('close', () => clearInterval(timer));
    sock.on('error', () => {});
  });
  const tick = setInterval(() => step(sim, 0.05), 50);
  server.on('close', () => clearInterval(tick));
  server.listen(port, '127.0.0.1');
  return server;
}

if (require.main === module) {
  start();
  console.log(`FAKE gateway (test fixture) on 127.0.0.1:${PORT}, token ${TOKEN}`);
}
module.exports = { start };
