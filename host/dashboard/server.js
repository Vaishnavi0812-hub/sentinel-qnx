#!/usr/bin/env node
/*
 * Sentinel dashboard server - zero dependencies (Node >= 18).
 *
 * Connects to the gateway running on the QNX target, relays telemetry to
 * browsers over Server-Sent Events, and forwards allow-listed commands.
 *
 *   SENTINEL_TARGET=192.168.122.10:9000 SENTINEL_TOKEN=... node server.js
 *   node server.js --record session.jsonl       # also save every frame
 *   node server.js --replay session.jsonl       # replay a recorded session (no target)
 *
 * Environment:
 *   SENTINEL_TARGET  host:port of the gateway          (required unless --replay)
 *   SENTINEL_TOKEN   gateway shared token              (required unless --replay)
 *   PORT             HTTP port                          (default 8080)
 *   BIND             HTTP bind address                  (default 127.0.0.1)
 *
 * SPDX-License-Identifier: MIT
 */
'use strict';

const http = require('http');
const net = require('net');
const fs = require('fs');
const path = require('path');
const readline = require('readline');

const args = process.argv.slice(2);
const argVal = (name) => { const i = args.indexOf(name); return i >= 0 ? args[i + 1] : undefined; };
const REPLAY = argVal('--replay');
const RECORD = argVal('--record');
const PORT = parseInt(process.env.PORT || '8080', 10);
const BIND = process.env.BIND || '127.0.0.1';
const TARGET = process.env.SENTINEL_TARGET || '';
const TOKEN = process.env.SENTINEL_TOKEN || '';
const PUBLIC = path.join(__dirname, 'public');

if (!REPLAY && (!TARGET || TOKEN.length < 8)) {
  console.error('Set SENTINEL_TARGET=<qnx-ip>:9000 and SENTINEL_TOKEN=<token, 8+ chars> (or use --replay <file>).');
  process.exit(1);
}

const { isAllowed } = require('./commands');

/* ---------------- browser fan-out (SSE) ---------------- */
const clients = new Set();
let linkUp = false;
let lastTelemetry = null;
const recentEvents = [];          // last 64 events, so late browsers see history

function broadcast(obj) {
  const data = `data: ${JSON.stringify(obj)}\n\n`;
  for (const res of clients) res.write(data);
}

function setLink(up, detail) {
  linkUp = up;
  broadcast({ type: 'link', up, detail, replay: !!REPLAY });
}

function onFrame(line) {
  let msg;
  try { msg = JSON.parse(line); } catch { return; }
  if (msg.type === 'telemetry') {
    for (const e of msg.events || []) {
      recentEvents.push(e);
      if (recentEvents.length > 64) recentEvents.shift();
    }
    lastTelemetry = msg;
  }
  broadcast(msg);
}

/* ---------------- gateway link ---------------- */
let sock = null;
let recorder = RECORD ? fs.createWriteStream(RECORD, { flags: 'a' }) : null;

function connect() {
  const [host, portStr] = TARGET.split(':');
  const s = net.createConnection({ host, port: parseInt(portStr || '9000', 10) });
  sock = s;
  s.setNoDelay(true);
  s.setTimeout(3000);
  s.on('connect', () => {
    s.write(`auth ${TOKEN}\n`);
    setLink(true, `connected to ${TARGET}`);
  });
  const rl = readline.createInterface({ input: s });
  rl.on('line', (line) => {
    if (recorder) recorder.write(`${Date.now()}\t${line}\n`);
    onFrame(line);
  });
  s.on('timeout', () => s.destroy(new Error('no telemetry for 3 s')));
  s.on('error', (err) => { setLink(false, err.message); });
  s.on('close', () => {
    if (sock === s) sock = null;
    setLink(false, 'disconnected - retrying');
    setTimeout(connect, 1000);
  });
}

function sendCommand(cmd) {
  if (REPLAY) return { ok: false, msg: 'replay mode: commands disabled' };
  if (!sock || !linkUp) return { ok: false, msg: 'not connected to target' };
  sock.write(`${cmd}\n`);
  return { ok: true, msg: 'sent' };
}

/* ---------------- replay ---------------- */
function startReplay(file) {
  const lines = fs.readFileSync(file, 'utf8').split('\n').filter(Boolean).map((l) => {
    const tab = l.indexOf('\t');
    return { at: parseInt(l.slice(0, tab), 10), line: l.slice(tab + 1) };
  });
  if (!lines.length) { console.error('empty recording'); process.exit(1); }
  console.log(`Replaying ${lines.length} frames from ${file}`);
  const play = () => {
    let i = 0;
    const t0 = Date.now(), r0 = lines[0].at;
    recentEvents.length = 0;
    const tick = () => {
      const now = Date.now() - t0;
      while (i < lines.length && lines[i].at - r0 <= now) onFrame(lines[i++].line);
      if (i < lines.length) setTimeout(tick, 20);
      else setTimeout(play, 3000);   // loop
    };
    tick();
  };
  setLink(true, `replaying ${path.basename(file)}`);
  play();
}

/* ---------------- HTTP ---------------- */
const MIME = { '.html': 'text/html; charset=utf-8', '.js': 'text/javascript; charset=utf-8',
  '.css': 'text/css; charset=utf-8', '.svg': 'image/svg+xml', '.ico': 'image/x-icon' };
const SECURITY_HEADERS = {
  'X-Content-Type-Options': 'nosniff',
  'X-Frame-Options': 'DENY',
  'Referrer-Policy': 'no-referrer',
  'Content-Security-Policy': "default-src 'self'; style-src 'self'; script-src 'self'; connect-src 'self'; img-src 'self' data:",
};

function serveStatic(req, res) {
  const urlPath = decodeURIComponent(new URL(req.url, 'http://x').pathname);
  const rel = urlPath === '/' ? 'index.html' : urlPath.replace(/^\/+/, '');
  const file = path.resolve(PUBLIC, rel);
  if (!file.startsWith(PUBLIC + path.sep)) { res.writeHead(403).end(); return; }
  fs.readFile(file, (err, buf) => {
    if (err) { res.writeHead(404, SECURITY_HEADERS).end('not found'); return; }
    res.writeHead(200, { ...SECURITY_HEADERS, 'Content-Type': MIME[path.extname(file)] || 'application/octet-stream',
      'Cache-Control': 'no-cache' });
    res.end(buf);
  });
}

const server = http.createServer((req, res) => {
  if (req.method === 'GET' && req.url === '/events') {
    res.writeHead(200, { ...SECURITY_HEADERS, 'Content-Type': 'text/event-stream', 'Cache-Control': 'no-cache',
      Connection: 'keep-alive' });
    res.write('retry: 1000\n\n');
    res.write(`data: ${JSON.stringify({ type: 'link', up: linkUp, replay: !!REPLAY })}\n\n`);
    if (recentEvents.length) res.write(`data: ${JSON.stringify({ type: 'history', events: recentEvents })}\n\n`);
    clients.add(res);
    req.on('close', () => clients.delete(res));
    return;
  }
  if (req.method === 'POST' && req.url === '/api/cmd') {
    /* same-origin only: browsers send Origin on cross-site POSTs */
    const origin = req.headers.origin;
    if (origin && origin !== `http://${req.headers.host}`) { res.writeHead(403).end(); return; }
    let body = '';
    req.on('data', (c) => { body += c; if (body.length > 512) req.destroy(); });
    req.on('end', () => {
      let cmd;
      try { cmd = JSON.parse(body).cmd; } catch { /* fallthrough */ }
      if (!isAllowed(cmd)) {
        res.writeHead(400, { 'Content-Type': 'application/json' }).end(JSON.stringify({ ok: false, msg: 'command not allowed' }));
        return;
      }
      const r = sendCommand(cmd);
      res.writeHead(r.ok ? 202 : 503, { 'Content-Type': 'application/json' }).end(JSON.stringify(r));
    });
    return;
  }
  if (req.method === 'GET') { serveStatic(req, res); return; }
  res.writeHead(405).end();
});

/* keep SSE connections alive through proxies */
setInterval(() => { for (const res of clients) res.write(': ping\n\n'); }, 15000);

server.listen(PORT, BIND, () => {
  console.log(`Sentinel dashboard: http://${BIND === '0.0.0.0' ? 'localhost' : BIND}:${PORT}`);
  if (REPLAY) startReplay(REPLAY); else connect();
});

