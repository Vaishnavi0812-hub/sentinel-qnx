/* Sentinel dashboard client. No dependencies.
 * SPDX-License-Identifier: MIT */
'use strict';

const $ = (id) => document.getElementById(id);
const WINDOW_S = 30;
const css = getComputedStyle(document.documentElement);
const color = (v) => css.getPropertyValue(v).trim();

const state = {
  history: [],          // {t, sp, truth, meas, band}
  last: null,
  linkUp: false,
  replay: false,
  events: [],
  seenEvents: new Set(),
  procRestarts: {},
  hover: null,
};

/* ------------------------------------------------------------------ */
/* Server link                                                        */
/* ------------------------------------------------------------------ */
const es = new EventSource('/events');
es.onmessage = (ev) => {
  let m;
  try { m = JSON.parse(ev.data); } catch { return; }
  if (m.type === 'telemetry') onTelemetry(m);
  else if (m.type === 'ack') toast(m.ok ? 'ok' : 'err', `${m.cmd}: ${m.msg}`);
  else if (m.type === 'link') onLink(m);
  else if (m.type === 'history') m.events.forEach(addEvent), renderEvents();
};
es.onerror = () => onLink({ up: false, detail: 'dashboard server unreachable' });

function onLink(m) {
  state.linkUp = !!m.up;
  if (m.replay !== undefined) state.replay = !!m.replay;
  $('link').classList.toggle('up', state.linkUp);
  $('link-text').textContent = m.detail || (state.linkUp ? 'connected' : 'disconnected');
  $('replay-banner').hidden = !state.replay;
  updateEnabled();
}

function updateEnabled() {
  const enabled = state.linkUp && !state.replay;
  document.querySelectorAll('button, input').forEach((el) => { el.disabled = !enabled; });
}

async function send(cmd) {
  try {
    const r = await fetch('/api/cmd', { method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ cmd }) });
    const body = await r.json().catch(() => ({}));
    if (!r.ok) toast('err', `${cmd}: ${body.msg || r.status}`);
    else toast('', `${cmd}…`);
  } catch (e) {
    toast('err', `${cmd}: ${e.message}`);
  }
}

let toastTimer;
function toast(kind, text) {
  const t = $('toast');
  t.className = `toast ${kind}`;
  t.textContent = text;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { t.textContent = ''; }, 6000);
}

/* ------------------------------------------------------------------ */
/* Controls                                                           */
/* ------------------------------------------------------------------ */
document.addEventListener('click', (e) => {
  const b = e.target.closest('button[data-cmd]');
  if (b) send(b.dataset.cmd);
});

function rateValue() {
  const input = $('rate');
  const v = Number(input.value);
  const err = $('form-error');
  if (!input.checkValidity() || !(v > 0 && v <= 400)) {
    err.textContent = 'Rate must be between 1 and 400 mL/h (drug-library limit).';
    err.hidden = false;
    return null;
  }
  err.hidden = true;
  return Math.round(v * 10) / 10;
}
$('therapy-form').addEventListener('submit', (e) => {
  e.preventDefault();
  const v = rateValue();
  if (v !== null) send(`start ${v}`);
});
$('btn-rate').addEventListener('click', () => {
  const v = rateValue();
  if (v !== null) send(`rate ${v}`);
});
$('btn-pi').addEventListener('click', () => {
  const on = state.last ? state.last.pi === 1 : true;
  send(`pi ${on ? 'off' : 'on'}`);
});

/* ------------------------------------------------------------------ */
/* Telemetry                                                          */
/* ------------------------------------------------------------------ */
function bandFor(m) {
  const c = m.ctrl;
  const procDown = m.procs.some((p) => p.state === 'rebooting' || p.state === 'failed');
  if (!m.therapy.running) return 'idle';
  if (procDown || c.age_ms < 0 || c.age_ms > 250 || c.state === 'SAFE_STOP') return 'crit';
  if (c.state === 'DEGRADED') return 'warn';
  return 'ok';
}

function onTelemetry(m) {
  state.last = m;
  const band = bandFor(m);
  const sensorValid = m.ctrl.age_ms >= 0 && m.ctrl.age_ms < 250 && !['TIMEOUT', 'DEAD'].includes(m.ctrl.sensor);
  if (state.history.length && m.t < state.history[state.history.length - 1].t) state.history = []; // target rebooted / replay looped
  state.history.push({
    t: m.t,
    sp: m.therapy.running ? m.therapy.sp : 0,
    truth: m.truth.flow,
    meas: sensorValid ? m.ctrl.meas : null,
    state: m.ctrl.state,
    band,
  });
  while (state.history.length && state.history[0].t < m.t - WINDOW_S) state.history.shift();
  (m.events || []).forEach(addEvent);
  if ((m.events || []).length) renderEvents();
  renderTiles(m, band);
  renderProcs(m);
  renderHist(m.ctrl.hist);
  scheduleChart();
}

const fmt = (v, d = 1) => (Number.isFinite(v) ? v.toFixed(d) : '-');
const fmtInt = (v) => (Number.isFinite(v) ? Math.round(v).toLocaleString('en-US') : '-');

function renderTiles(m, band) {
  const st = $('v-state');
  const label = m.ctrl.age_ms < 0 || m.ctrl.age_ms > 250 ? 'NO CONTROL' : m.ctrl.state.replace('_', ' ');
  st.className = 'tile-value status ' + ({ ok: 'st-good', warn: 'st-warning', crit: 'st-critical', idle: 'st-idle' }[band]);
  st.querySelector('.status-text').textContent = label;
  $('v-sensor').textContent = `sensor ${m.ctrl.sensor.toLowerCase()} · ${fmtInt(m.ctrl.rejected)} samples rejected`;

  $('v-flow').textContent = fmt(m.truth.flow);
  $('v-sp').textContent = m.therapy.running ? fmt(m.therapy.sp) : 'none';
  const presc = m.truth.prescribed, deliv = m.truth.delivered;
  $('v-dose').textContent = presc > 0.0005 ? `${deliv >= presc ? '+' : ''}${fmt(((deliv - presc) / presc) * 100, 2)}` : '-';
  $('v-deliv').textContent = fmt(deliv, 3);
  $('v-presc').textContent = fmt(presc, 3);
  $('v-intr').textContent = fmt(m.truth.interrupted_s, 1);
  $('v-miss').textContent = fmtInt(m.ctrl.misses);
  $('v-cycles').textContent = fmtInt(m.ctrl.cycles);
  $('v-lat').textContent = fmtInt(m.ctrl.lat_max);
  $('v-latlast').textContent = fmtInt(m.ctrl.lat_last);

  $('alarm').hidden = !m.therapy.alarm;
  $('alarm-text').textContent = m.therapy.alarm_text;

  $('mode-isolated').classList.toggle('active', m.mode === 'isolated');
  $('mode-monolithic').classList.toggle('active', m.mode === 'monolithic');
  $('arch-hint').textContent = m.mode === 'isolated'
    ? 'one process per component · each restartable alone'
    : `one process for everything · any fault = full reboot (${fmt(m.reboot_s, 0)} s, simulated)`;

  const pi = $('btn-pi');
  pi.textContent = `Priority inheritance: ${m.pi ? 'on' : 'OFF'}`;
  pi.classList.toggle('on', !!m.pi);
  pi.classList.toggle('off', !m.pi);
  pi.disabled = !state.linkUp || state.replay || m.mode !== 'isolated';
  $('btn-hog').textContent = m.hog.on ? `CPU load: ${fmt(m.hog.left, 0)} s left` : 'CPU load 15 s';

  const sys = $('sysline');
  sys.textContent = '';
  const items = [
    `motor duty ${fmt(m.truth.motor * 100, 1)} %${m.truth.wdt_tripped ? ' · hardware watchdog TRIPPED' : ''}`,
    `controller output ${fmt(m.ctrl.u * 100, 1)} %`,
    `sensor timeouts ${fmtInt(m.ctrl.timeouts)}`,
    `CPU load ${m.hog.on ? `ON at priority ${m.hog.prio}` : 'off'}`,
  ];
  for (const s of items) { const span = document.createElement('span'); span.textContent = s; sys.appendChild(span); }
}

function renderProcs(m) {
  const tb = $('procs');
  const prioLabel = { pumpd: 'driver', flowsensord: 'driver', controller: 'safety-critical', monolith: 'everything' };
  const rows = m.procs.map((p) => {
    const tr = document.createElement('tr');
    const prev = state.procRestarts[p.name];
    if (prev !== undefined && p.restarts > prev) tr.className = 'flash';
    state.procRestarts[p.name] = p.restarts;
    const cells = [
      [p.name, 'name'],
      [p.pid > 0 ? String(p.pid) : '-'],
      [`${p.prio} · ${prioLabel[p.name] || ''}`],
      null,
      [String(p.restarts)],
      [p.recovery_ms > 0 ? (p.recovery_ms >= 1000 ? `${fmt(p.recovery_ms / 1000, 1)} s` : `${fmt(p.recovery_ms, 1)} ms`) : '-'],
    ];
    cells.forEach((c, i) => {
      const td = document.createElement('td');
      if (i === 3) {
        const chip = document.createElement('span');
        chip.className = `chip ${p.state}`;
        chip.textContent = p.state;
        td.appendChild(chip);
      } else {
        td.textContent = c[0];
        if (c[1]) td.className = c[1];
      }
      tr.appendChild(td);
    });
    return tr;
  });
  tb.replaceChildren(...rows);
}

function addEvent(e) {
  if (state.seenEvents.has(e.id)) return;
  state.seenEvents.add(e.id);
  state.events.push(e);
  state.events.sort((a, b) => a.id - b.id);
  if (state.events.length > 200) state.seenEvents.delete(state.events.shift().id);
}

function renderEvents() {
  const ol = $('events');
  const items = state.events.slice().reverse().map((e) => {
    const li = document.createElement('li');
    const t = document.createElement('span'); t.className = 't'; t.textContent = `${e.t.toFixed(2)} s`;
    const lv = document.createElement('span'); lv.className = `lv ${e.level}`; lv.setAttribute('aria-label', e.level);
    const tx = document.createElement('span'); tx.textContent = e.text;
    li.append(t, lv, tx);
    return li;
  });
  ol.replaceChildren(...items);
}

const HIST_LABELS = ['< 50 µs', '50–100 µs', '100–250 µs', '250–500 µs', '0.5–1 ms', '1–2 ms', '2–5 ms', '≥ 5 ms'];
function renderHist(h) {
  const total = h.reduce((a, b) => a + b, 0) || 1;
  const max = Math.max(...h, 1);
  const el = $('hist');
  const parts = [];
  h.forEach((n, i) => {
    const l = document.createElement('span'); l.className = 'lbl'; l.textContent = HIST_LABELS[i];
    const bar = document.createElement('span'); bar.className = 'bar';
    const fill = document.createElement('i'); fill.style.width = `${(n / max) * 100}%`; bar.appendChild(fill);
    const v = document.createElement('span'); v.className = 'val';
    v.textContent = `${n.toLocaleString('en-US')} (${((n / total) * 100).toFixed(n && n / total < 0.001 ? 3 : 1)} %)`;
    parts.push(l, bar, v);
  });
  el.replaceChildren(...parts);
}

/* ------------------------------------------------------------------ */
/* Chart (canvas)                                                     */
/* ------------------------------------------------------------------ */
const canvas = $('chart');
const ctx = canvas.getContext('2d');
let chartQueued = false;
function scheduleChart() {
  if (!chartQueued) { chartQueued = true; requestAnimationFrame(() => { chartQueued = false; drawChart(); }); }
}
window.addEventListener('resize', scheduleChart);

const PAD = { l: 44, r: 112, t: 10, b: 26 };

function niceMax(v) {
  const steps = [50, 100, 150, 200, 250, 300, 400, 500, 600, 700];
  return steps.find((s) => s >= v) || Math.ceil(v / 100) * 100;
}

function geometry() {
  const w = canvas.clientWidth, h = canvas.clientHeight;
  const hist = state.history;
  const tEnd = hist.length ? hist[hist.length - 1].t : WINDOW_S;
  const tStart = tEnd - WINDOW_S;
  let vmax = 50;
  for (const p of hist) vmax = Math.max(vmax, p.sp, p.truth, p.meas ?? 0);
  const yMax = niceMax(vmax * 1.1);
  const x = (t) => PAD.l + ((t - tStart) / WINDOW_S) * (w - PAD.l - PAD.r);
  const y = (v) => PAD.t + (1 - Math.min(v, yMax) / yMax) * (h - PAD.t - PAD.b);
  return { w, h, tStart, tEnd, yMax, x, y };
}

function drawChart() {
  const dpr = window.devicePixelRatio || 1;
  const { w, h, tStart, tEnd, yMax, x, y } = geometry();
  if (canvas.width !== Math.round(w * dpr) || canvas.height !== Math.round(h * dpr)) {
    canvas.width = Math.round(w * dpr);
    canvas.height = Math.round(h * dpr);
  }
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);
  const hist = state.history;
  const plotR = w - PAD.r;

  // state bands
  for (let i = 0; i < hist.length; i++) {
    const p = hist[i];
    if (p.band !== 'warn' && p.band !== 'crit') continue;
    const x0 = x(p.t), x1 = i + 1 < hist.length ? x(hist[i + 1].t) : x0 + 2;
    ctx.fillStyle = p.band === 'warn' ? 'rgba(251,179,21,0.16)' : 'rgba(220,60,61,0.20)';
    ctx.fillRect(x0, PAD.t, Math.max(1, x1 - x0 + 0.5), h - PAD.t - PAD.b);
  }

  // grid + axes
  ctx.font = '11px system-ui, -apple-system, "Segoe UI", sans-serif';
  ctx.textBaseline = 'middle';
  const yStep = yMax <= 100 ? 25 : yMax <= 300 ? 50 : 100;
  for (let v = 0; v <= yMax; v += yStep) {
    ctx.strokeStyle = v === 0 ? color('--axis') : color('--grid');
    ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(PAD.l, Math.round(y(v)) + 0.5); ctx.lineTo(plotR, Math.round(y(v)) + 0.5); ctx.stroke();
    ctx.fillStyle = color('--text-secondary');
    ctx.textAlign = 'right';
    ctx.fillText(String(v), PAD.l - 8, y(v));
  }
  ctx.textAlign = 'center';
  ctx.textBaseline = 'top';
  for (let s = Math.ceil(tStart / 5) * 5; s <= tEnd; s += 5) {
    ctx.fillText(`${Math.round(s - tEnd)} s`, x(s), h - PAD.b + 8);
  }
  ctx.save();
  ctx.translate(12, PAD.t + (h - PAD.t - PAD.b) / 2);
  ctx.rotate(-Math.PI / 2);
  ctx.textBaseline = 'middle';
  ctx.fillText('mL/h', 0, 0);
  ctx.restore();

  const line = (key, stroke, dash) => {
    ctx.strokeStyle = stroke;
    ctx.lineWidth = 2;
    ctx.lineJoin = 'round';
    ctx.setLineDash(dash || []);
    ctx.beginPath();
    let pen = false;
    for (const p of hist) {
      const v = p[key];
      if (v === null || v === undefined) { pen = false; continue; }
      if (!pen) { ctx.moveTo(x(p.t), y(v)); pen = true; } else ctx.lineTo(x(p.t), y(v));
    }
    ctx.stroke();
    ctx.setLineDash([]);
  };
  line('sp', color('--series-presc'), [5, 4]);
  line('meas', color('--series-meas'));
  line('truth', color('--series-true'));

  // direct labels at the right end (avoid collisions)
  const lastP = hist[hist.length - 1];
  if (lastP) {
    const labels = [
      { text: 'Patient', v: lastP.truth, c: color('--series-true') },
      { text: 'Sensor', v: lastP.meas, c: color('--series-meas') },
      { text: 'Prescribed', v: lastP.sp, c: color('--series-presc') },
    ].filter((l) => l.v !== null && l.v !== undefined).map((l) => ({ ...l, yy: y(l.v) }));
    labels.sort((a, b) => a.yy - b.yy);
    for (let i = 1; i < labels.length; i++) if (labels[i].yy - labels[i - 1].yy < 14) labels[i].yy = labels[i - 1].yy + 14;
    ctx.textAlign = 'left';
    ctx.textBaseline = 'middle';
    for (const l of labels) {
      ctx.fillStyle = l.c;
      ctx.beginPath(); ctx.arc(plotR + 8, l.yy, 3, 0, Math.PI * 2); ctx.fill();
      ctx.fillStyle = color('--text-primary');
      ctx.fillText(`${l.text} ${l.v.toFixed(0)}`, plotR + 15, l.yy);
    }
  }

  // hover crosshair
  if (state.hover !== null && hist.length) {
    const hx = state.hover;
    let best = hist[0];
    for (const p of hist) if (Math.abs(x(p.t) - hx) < Math.abs(x(best.t) - hx)) best = p;
    const bx = x(best.t);
    ctx.strokeStyle = color('--axis');
    ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(bx + 0.5, PAD.t); ctx.lineTo(bx + 0.5, h - PAD.b); ctx.stroke();
    for (const [k, c] of [['truth', '--series-true'], ['meas', '--series-meas'], ['sp', '--series-presc']]) {
      if (best[k] === null) continue;
      ctx.fillStyle = color(c);
      ctx.strokeStyle = color('--surface-1');
      ctx.lineWidth = 2;
      ctx.beginPath(); ctx.arc(bx, y(best[k]), 4, 0, Math.PI * 2); ctx.fill(); ctx.stroke();
    }
    showTooltip(best, bx, tEnd);
  }
  renderTable();
}

function showTooltip(p, bx, tEnd) {
  const tt = $('tooltip');
  tt.hidden = false;
  tt.replaceChildren();
  const head = document.createElement('div');
  head.className = 'tt-row';
  head.textContent = `${(p.t - tEnd).toFixed(2)} s · ${p.state.replace('_', ' ')}`;
  tt.appendChild(head);
  for (const [label, v, c] of [['Patient', p.truth, '--series-true'], ['Sensor', p.meas, '--series-meas'],
    ['Prescribed', p.sp, '--series-presc']]) {
    const row = document.createElement('div'); row.className = 'tt-row';
    const k = document.createElement('span'); k.className = 'tt-k';
    const sw = document.createElement('i'); sw.className = 'sw'; sw.style.background = color(c);
    k.append(sw, document.createTextNode(label));
    const val = document.createElement('span'); val.className = 'tt-v';
    val.textContent = v === null ? 'no reading' : `${v.toFixed(1)} mL/h`;
    row.append(k, val);
    tt.appendChild(row);
  }
  const wrap = canvas.parentElement.clientWidth;
  const left = bx + 14 + 180 > wrap ? bx - 194 : bx + 14;
  tt.style.left = `${left}px`;
  tt.style.top = '12px';
}

canvas.addEventListener('mousemove', (e) => {
  const r = canvas.getBoundingClientRect();
  state.hover = e.clientX - r.left;
  scheduleChart();
});
canvas.addEventListener('mouseleave', () => { state.hover = null; $('tooltip').hidden = true; scheduleChart(); });

let tableTick = 0;
function renderTable() {
  if (!document.querySelector('.table-view').open || (tableTick++ % 10)) return;
  const rows = state.history.slice(-20).reverse().map((p) => {
    const tr = document.createElement('tr');
    for (const v of [p.t.toFixed(2), p.sp.toFixed(1), p.truth.toFixed(1), p.meas === null ? '-' : p.meas.toFixed(1), p.state]) {
      const td = document.createElement('td'); td.textContent = v; tr.appendChild(td);
    }
    return tr;
  });
  $('flow-table').querySelector('tbody').replaceChildren(...rows);
}

updateEnabled();
drawChart();
