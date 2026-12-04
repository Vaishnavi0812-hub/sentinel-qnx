/*
 * Dashboard server tests: command allow-list, static-file safety, the
 * gateway link (auth + telemetry relay), command forwarding and CSRF guard.
 * Uses the fake gateway fixture; run with:  node --test test/
 * SPDX-License-Identifier: MIT
 */
'use strict';
const test = require('node:test');
const assert = require('node:assert');
const http = require('node:http');
const path = require('node:path');
const { spawn } = require('node:child_process');
const { isAllowed } = require('../commands');
const fake = require('./fake-gateway');

test('allow-list accepts valid commands', () => {
  for (const c of ['start 120', 'rate 45.5', 'stop', 'ack', 'fault sensor crash', 'fault sensor clear',
    'fault pump crash', 'fault controller freeze', 'hog on 15', 'hog off', 'pi off', 'mode monolithic']) {
    assert.ok(isAllowed(c), c);
  }
});

test('allow-list rejects anything else', () => {
  for (const c of ['', 'start', 'start -1', 'start 1e9', 'start 120; rm -rf /', 'fault sensor', 'fault pump hang',
    'mode linux', 'auth x', 'rate 12345', 'hog on 9999', 'stop\nstart 400', null, 42, 'x'.repeat(100)]) {
    assert.ok(!isAllowed(c), String(c));
  }
});

function get(port, p, opts = {}) {
  return new Promise((resolve, reject) => {
    const req = http.request({ host: '127.0.0.1', port, path: p, ...opts }, (res) => {
      let body = '';
      res.on('data', (d) => { body += d; });
      res.on('end', () => resolve({ status: res.statusCode, body, headers: res.headers }));
    });
    req.on('error', reject);
    if (opts.body) req.write(opts.body);
    req.end();
  });
}

function sseFrames(port, n) {
  return new Promise((resolve, reject) => {
    const frames = [];
    const req = http.get({ host: '127.0.0.1', port, path: '/events' }, (res) => {
      let buf = '';
      res.on('data', (d) => {
        buf += d;
        let i;
        while ((i = buf.indexOf('\n\n')) >= 0) {
          const chunk = buf.slice(0, i); buf = buf.slice(i + 2);
          const line = chunk.split('\n').find((l) => l.startsWith('data: '));
          if (line) frames.push(JSON.parse(line.slice(6)));
          if (frames.filter((f) => f.type === 'telemetry').length >= n) { req.destroy(); resolve(frames); }
        }
      });
    });
    req.on('error', (e) => (e.code === 'ECONNRESET' ? null : reject(e)));
    setTimeout(() => { req.destroy(); reject(new Error('timeout waiting for SSE frames')); }, 5000);
  });
}

test('end to end through the fake gateway', async (t) => {
  const gwPort = 19000 + Math.floor(Math.random() * 500);
  const httpPort = gwPort + 1000;
  const gw = fake.start(gwPort, 'secret-token-1');
  const srv = spawn(process.execPath, [path.join(__dirname, '..', 'server.js')], {
    env: { ...process.env, SENTINEL_TARGET: `127.0.0.1:${gwPort}`, SENTINEL_TOKEN: 'secret-token-1', PORT: String(httpPort) },
    stdio: 'ignore',
  });
  t.after(() => { srv.kill(); gw.close(); });
  await new Promise((r) => setTimeout(r, 700));

  await t.test('serves the UI with security headers', async () => {
    const r = await get(httpPort, '/');
    assert.strictEqual(r.status, 200);
    assert.match(r.body, /Sentinel/);
    assert.match(r.headers['content-security-policy'], /default-src 'self'/);
    assert.strictEqual(r.headers['x-frame-options'], 'DENY');
  });

  await t.test('blocks path traversal', async () => {
    const r = await get(httpPort, '/..%2f..%2fserver.js');
    assert.ok(r.status === 403 || r.status === 404, `status ${r.status}`);
    assert.doesNotMatch(r.body, /require\('http'\)/);
  });

  await t.test('relays authenticated telemetry', async () => {
    const frames = await sseFrames(httpPort, 3);
    const tel = frames.filter((f) => f.type === 'telemetry');
    assert.ok(tel.length >= 3);
    assert.ok('ctrl' in tel[0] && 'truth' in tel[0] && Array.isArray(tel[0].procs));
    assert.ok(frames.some((f) => f.type === 'link' && f.up));
  });

  await t.test('forwards allowed commands and the target acts on them', async () => {
    const r = await get(httpPort, '/api/cmd', { method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ cmd: 'start 150' }) });
    assert.strictEqual(r.status, 202);
    await new Promise((res) => setTimeout(res, 300));
    const frames = await sseFrames(httpPort, 1);
    const tel = frames.filter((f) => f.type === 'telemetry').pop();
    assert.strictEqual(tel.therapy.running, 1);
    assert.strictEqual(tel.therapy.sp, 150);
  });

  await t.test('rejects disallowed commands', async () => {
    const r = await get(httpPort, '/api/cmd', { method: 'POST', body: JSON.stringify({ cmd: 'start 9999' }) });
    assert.strictEqual(r.status, 400);
  });

  await t.test('rejects cross-origin command posts', async () => {
    const r = await get(httpPort, '/api/cmd', { method: 'POST', headers: { Origin: 'http://evil.example' },
      body: JSON.stringify({ cmd: 'stop' }) });
    assert.strictEqual(r.status, 403);
  });
});

test('gateway link refuses a wrong token', async () => {
  const net = require('node:net');
  const port = 20000 + Math.floor(Math.random() * 500);
  const gw = fake.start(port, 'right-token-1');
  try {
    const reply = await new Promise((resolve, reject) => {
      const s = net.createConnection({ host: '127.0.0.1', port }, () => s.write('auth wrong-token\n'));
      let buf = '';
      s.on('data', (d) => { buf += d; });
      s.on('close', () => resolve(buf));
      s.on('error', reject);
    });
    assert.match(reply, /"ok":false/);
    assert.doesNotMatch(reply, /telemetry/);
  } finally {
    gw.close();
  }
});
