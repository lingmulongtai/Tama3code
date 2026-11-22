// T3 Code -> ESP32 bridge: subscribes to T3 server config, serves compact usage JSON.
import fs from 'node:fs';
import http from 'node:http';
import crypto from 'node:crypto';
import { execFileSync } from 'node:child_process';
import os from 'node:os';
import { createVoice } from './voice.mjs';

const T3 = process.env.T3_URL || 'http://127.0.0.1:3773';
const PORT = Number(process.env.PORT || 8787);
const KEYFILE = new URL('.bridge-key', import.meta.url);
let key = process.env.BRIDGE_KEY;
if (!key) { try { key = fs.readFileSync(KEYFILE, 'utf8').trim(); } catch { key = crypto.randomBytes(12).toString('hex'); fs.writeFileSync(KEYFILE, key, { mode: 0o600 }); } }
const token = () => JSON.parse(fs.readFileSync(new URL('.token.json', import.meta.url), 'utf8')).access_token;

let state = { ok: false, updatedAt: 0, activity: 'idle', providers: [] };
let activity = 'idle';
let liveThreads = []; // live T3 threads, most recently used first: { id, title, status }
const TARGET_FILE = new URL('.voice-target', import.meta.url);
let targetMode = 'latest'; // 'latest' or a thread id chosen on the device
try { targetMode = fs.readFileSync(TARGET_FILE, 'utf8').trim() || 'latest'; } catch {}
const resolveTarget = () => (targetMode !== 'latest' && liveThreads.find((t) => t.id === targetMode)) || liveThreads[0] || null;

const SHORT_PROVIDER = { Antigravity: 'AG' };
const shortName = (n) => SHORT_PROVIDER[n] || (n.length > 8 ? n.slice(0, 8) : n);
const shortLabel = (l) => (l || '')
  .replace('Claude & GPT (shared)', 'C+GPT').replace('Gemini 4 Argon', 'Gem4')
  .replace(/\s*·\s*/g, ' ').replace('5-hour', '5h').trim();

const compact = (config) => ({
  ok: true,
  updatedAt: Date.now(),
  activity,
  serverTime: config.serverTime,
  providers: (config.providers || [])
    .filter((p) => p.enabled && p.usageLimits && (p.usageLimits.windows?.length || (p.usageLimits.unavailable && p.usageLimits.unavailable.reason !== 'unsupported')))
    .map((p) => ({
      id: p.instanceId, name: shortName(p.displayName), status: p.status,
      windows: (p.usageLimits.windows?.length ? p.usageLimits.windows : [{ kind: 'na', label: '', usedPercent: -1, resetsAt: null }]).map((w) => ({
        kind: w.kind, label: shortLabel(w.label), used: w.usedPercent, resetsAt: w.resetsAt, mins: w.windowDurationMins,
        resetIn: w.resetsAt ? Math.max(0, Math.floor((Date.parse(w.resetsAt) - Date.now()) / 1000)) : 0,
      })),
    })),
});

// Thread activity -> pet mood. Polls a one-shot shell snapshot (the stream's delta shape is not needed).
function moodOf(threads) {
  const now = Date.now();
  const live = threads.filter((t) => !t.archivedAt && !t.deletedAt);
  if (live.some((t) => t.pendingRuntimeRequest || t.status === 'waiting')) return 'waiting';
  if (live.some((t) => ['preparing', 'queued', 'starting', 'running'].includes(t.status))) return 'running';
  const recent = (t, ms) => t.latestRunCompletedAt && now - Date.parse(t.latestRunCompletedAt) < ms;
  if (live.some((t) => t.status === 'failed' && recent(t, 30000))) return 'failed';
  if (live.some((t) => t.status === 'completed' && recent(t, 15000))) return 'done';
  return 'idle';
}

async function pollActivity() {
  const r = await fetch(`${T3}/api/auth/websocket-ticket/rpc`, { method: 'POST', headers: { authorization: `Bearer ${token()}` } });
  if (!r.ok) throw new Error(`ticket ${r.status}`);
  const { ticket } = await r.json();
  const ws = new WebSocket(`${T3.replace('http', 'ws')}/ws?orchestrationProtocol=2&wsTicket=${encodeURIComponent(ticket)}`);
  await new Promise((res, rej) => { ws.onopen = res; ws.onerror = () => rej(new Error('ws error')); });
  const snap = await new Promise((res, rej) => {
    const timer = setTimeout(() => rej(new Error('shell timeout')), 8000);
    ws.onmessage = (e) => {
      const m = JSON.parse(String(e.data));
      const v = m._tag === 'Chunk' && m.values.find((x) => x.kind === 'snapshot' && x.snapshot?.threads);
      if (v) { clearTimeout(timer); res(v.snapshot); }
    };
    ws.send(JSON.stringify({ _tag: 'Request', id: '2', tag: 'orchestration.subscribeShell', payload: {}, headers: [] }));
  });
  ws.close();
  activity = moodOf(snap.threads);
  const stamp = (t) => Date.parse(t.latestUserMessageAt || t.updatedAt || 0) || 0;
  liveThreads = snap.threads
    .filter((t) => !t.archivedAt && !t.deletedAt)
    .sort((a, b) => stamp(b) - stamp(a))
    .map((t) => ({ id: t.id, title: t.title || '', status: t.status }));
  state.activity = activity;
}

(async () => { for (;;) { try { await pollActivity(); } catch (e) { console.error('activity:', e.message); } await new Promise((r) => setTimeout(r, 3000)); } })();

async function connect() {
  const r = await fetch(`${T3}/api/auth/websocket-ticket/rpc`, { method: 'POST', headers: { authorization: `Bearer ${token()}` } });
  if (!r.ok) throw new Error(`ticket ${r.status}`);
  const { ticket } = await r.json();
  const ws = new WebSocket(`${T3.replace('http', 'ws')}/ws?orchestrationProtocol=2&wsTicket=${encodeURIComponent(ticket)}`);
  await new Promise((res, rej) => { ws.onopen = res; ws.onerror = () => rej(new Error('ws error')); });
  ws.send(JSON.stringify({ _tag: 'Request', id: '1', tag: 'subscribeServerConfig', payload: {}, headers: [] }));
  let cfg = null;
  ws.onmessage = (e) => {
    const m = JSON.parse(String(e.data));
    if (m._tag === 'Ping') { ws.send(JSON.stringify({ _tag: 'Pong' })); return; }
    if (m._tag !== 'Chunk') return;
    for (const v of m.values) {
      if (v.type === 'snapshot') cfg = v.config;
      else if (cfg && v.type === 'providerStatuses' && v.payload?.providers) cfg.providers = v.payload.providers;
      else if (cfg && v.payload?.providers) cfg.providers = v.payload.providers;
      if (cfg) state = compact(cfg);
    }
  };
  await new Promise((res) => { ws.onclose = res; });
}

(async () => { for (;;) { try { await connect(); } catch (e) { console.error('t3:', e.message); } state.ok = false; await new Promise((r) => setTimeout(r, 5000)); } })();

http.createServer(async (req, res) => {
  const u = new URL(req.url, 'http://x');
  if (u.searchParams.get('key') !== key) { res.writeHead(404).end(); return; }
  const send = (obj) => res.writeHead(200, { 'content-type': 'application/json' }).end(JSON.stringify(obj));
  if (u.pathname === '/state') return send({ ...state, voice: voiceOut(), threads: threadsOut(), target: targetMode });
  if (u.pathname === '/voice/target') { setTarget(u.searchParams.get('id') || 'latest'); return send({ threads: threadsOut(), target: targetMode, voice: voiceOut() }); }
  if (u.pathname === '/voice' && req.method === 'POST') {
    const chunks = [];
    for await (const c of req) chunks.push(c);
    return send({ voice: await voice.handleAudio(Buffer.concat(chunks)).then(() => voiceOut()) });
  }
  const id = Number(u.searchParams.get('id'));
  if (u.pathname === '/voice/send') return send({ voice: await voice.confirm(id).then(() => voiceOut()) });
  if (u.pathname === '/voice/cancel') { voice.cancel(id); return send({ voice: voiceOut() }); }
  res.writeHead(404).end();
}).listen(PORT, '0.0.0.0', () => {
  console.log(`bridge on :${PORT} (key in .bridge-key)`);
  // Paste one of these into the device's Wi-Fi setup form (PWR x2 -> Wi-Fi setup).
  for (const addrs of Object.values(os.networkInterfaces()))
    for (const a of addrs || []) if (a.family === 'IPv4' && !a.internal) console.log(`device URL: http://${a.address}:${PORT}/state?key=${key}`);
});

const voice = createVoice({ t3: T3, token, getTarget: resolveTarget, onChange: () => pushSerial() });
const RUNNING = ['preparing', 'queued', 'starting', 'running', 'waiting'];
const threadsOut = () => liveThreads.slice(0, 8).map((t) => ({ id: t.id, t: [...t.title].slice(0, 36).join(''), r: RUNNING.includes(t.status) ? 1 : 0 }));
function setTarget(id) {
  targetMode = id && id !== 'latest' ? id : 'latest';
  try { fs.writeFileSync(TARGET_FILE, targetMode); } catch {}
  voice.retarget(resolveTarget());
  pushSerial();
}
const voiceOut = () => (voice.state.id ? { id: voice.state.id, st: voice.state.st, text: voice.state.text.length > 480 ? voice.state.text.slice(0, 479) + '…' : voice.state.text, to: voice.state.to, err: voice.state.err } : undefined);

// Drop fields the firmware ignores so a line stays small.
const slim = (s) => ({ ok: s.ok, activity: s.activity, voice: voiceOut(), threads: threadsOut(), target: targetMode, providers: s.providers.map((p) => ({ name: p.name, windows: p.windows.map((w) => ({ label: w.label, used: w.used, resetIn: w.resetIn })) })) });

// Dev mode: `node bridge.mjs --serial /dev/cu.usbmodemXXXX` pushes one JSON line every 3s over USB.
let pushSerial = () => {};
const si = process.argv.indexOf('--serial');
if (si > 0) {
  const dev = process.argv[si + 1];
  let fd = null;
  let rbuf = Buffer.alloc(0);
  const drop = () => { if (fd !== null) { try { fs.closeSync(fd); } catch {} fd = null; rbuf = Buffer.alloc(0); } };
  // Device -> bridge frames: "@@VOICE <bytes>\n" + PCM, "@@SEND <id>\n", "@@CANCEL <id>\n"; other lines are logs.
  let lastRx = Date.now();
  let waitingFrame = false;
  const onData = async (chunk) => {
    lastRx = Date.now();
    if (process.env.BRIDGE_DEBUG) console.log(`serial rx ${chunk.length} bytes`);
    rbuf = Buffer.concat([rbuf, chunk]);
    for (;;) {
      const nl = rbuf.indexOf(10);
      if (nl < 0) { if (rbuf.length > 65536) rbuf = Buffer.alloc(0); return; }
      waitingFrame = false;
      const line = rbuf.subarray(0, nl).toString('latin1');
      if (line.startsWith('@@VOICE ')) {
        const n = Number(line.slice(8));
        if (process.env.BRIDGE_DEBUG) console.log(`${Date.now()} voice frame header: ${n} bytes, have ${rbuf.length - nl - 1}`);
        if (rbuf.length < nl + 1 + n) { waitingFrame = true; return; } // wait for the rest of the audio
        waitingFrame = false;
        const pcm = Buffer.from(rbuf.subarray(nl + 1, nl + 1 + n));
        rbuf = rbuf.subarray(nl + 1 + n);
        voice.handleAudio(pcm);
      } else {
        rbuf = rbuf.subarray(nl + 1);
        if (line.startsWith('@@SEND ')) voice.confirm(Number(line.slice(7)));
        else if (line.startsWith('@@CANCEL ')) voice.cancel(Number(line.slice(9)));
        else if (line.startsWith('@@TARGET ')) setTarget(line.slice(9).trim());
      }
    }
  };
  const open = () => {
    try {
      execFileSync('stty', ['-f', dev, '115200', 'raw', '-echo', '-hupcl'], { stdio: 'ignore' });
      fd = fs.openSync(dev, 'r+');
      const rs = fs.createReadStream(null, { fd, autoClose: false });
      rs.on('data', onData);
      rs.on('error', drop);
      console.log(`serial -> ${dev}`);
    } catch { drop(); }
  };
  pushSerial = () => { if (fd === null || process.env.BRIDGE_NO_PUSH) return; try { fs.writeSync(fd, JSON.stringify(slim(state)) + '\n'); } catch { drop(); } };
  // A voice frame that stops arriving (dropped bytes) must not swallow the frames that follow it.
  setInterval(() => {
    if (waitingFrame && Date.now() - lastRx > 2500) {
      waitingFrame = false;
      rbuf = Buffer.alloc(0);
      voice.fail('upload incomplete, try again');
    }
  }, 500);
  open();
  // The board re-enumerates when it resets or is re-flashed; keep retrying instead of exiting.
  setInterval(() => (fd === null ? open() : pushSerial()), 3000);
}
