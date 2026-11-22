// T3 Code -> ESP32 bridge: subscribes to T3 server config, serves compact usage JSON.
import fs from 'node:fs';
import http from 'node:http';
import crypto from 'node:crypto';
import { execFileSync, spawn } from 'node:child_process';
import os from 'node:os';
import { createVoice, isRunning } from './voice.mjs';
import { pair, renewIn, TOKEN_FILE } from './pair.mjs';
import { createRpc } from './t3rpc.mjs';

const T3 = process.env.T3_URL || 'http://127.0.0.1:3773';
const PORT = Number(process.env.PORT || 8787);
const KEYFILE = new URL('.bridge-key', import.meta.url);
let key = process.env.BRIDGE_KEY;
if (!key) { try { key = fs.readFileSync(KEYFILE, 'utf8').trim(); } catch { key = crypto.randomBytes(12).toString('hex'); fs.writeFileSync(KEYFILE, key, { mode: 0o600 }); } }
const token = () => JSON.parse(fs.readFileSync(TOKEN_FILE, 'utf8')).access_token;
// Keep the T3 token fresh on an always-on machine (needs the `t3` CLI on PATH).
async function renewToken() {
  if (renewIn() > 0) return;
  try { await pair(T3); console.log('T3 token renewed'); } catch (e) { console.error('token renewal:', e.message); }
}
await renewToken();
setInterval(renewToken, 6 * 3600e3);

let state = { ok: false, updatedAt: 0, activity: 'idle', providers: [] };
let activity = 'idle';
let liveThreads = []; // live T3 threads, most recently used first
const TARGET_FILE = new URL('.voice-target', import.meta.url);
let targetMode = 'latest'; // 'latest', 'new' (a new chat without a project) or a thread id chosen on the device
try { targetMode = fs.readFileSync(TARGET_FILE, 'utf8').trim() || 'latest'; } catch {}
const NEW_CHAT = { id: 'new', isNew: true, title: '新しいチャット', status: 'idle' };
const resolveTarget = () => (targetMode === 'new' ? NEW_CHAT : null)
  || (targetMode !== 'latest' && liveThreads.find((t) => t.id === targetMode)) || liveThreads[0] || null;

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
    .map((t) => ({
      id: t.id, title: t.title || '', status: t.status, activeRunId: t.activeRunId || null,
      modelSelection: t.modelSelection, runtimeMode: t.runtimeMode, interactionMode: t.interactionMode,
      updatedAt: t.updatedAt || '',
    }));
  voice.refresh(resolveTarget());
  state.activity = activity;
}

const rpc = createRpc(T3, token);

// Open pull requests across the projects T3 knows (newest first), for the device's PR list.
let prs = [];
async function pollPrs() {
  const v = await rpc('pullRequests.list', { state: 'open', involvement: 'all', limit: 30 }, 30000);
  prs = v.entries
    .sort((a, b) => Date.parse(b.updatedAt) - Date.parse(a.updatedAt))
    .slice(0, 8)
    .map((p) => ({
      r: p.repository.split('/').pop().slice(0, 22), n: p.number, t: [...p.title].slice(0, 60).join(''),
      c: p.isDraft ? 'draft' : p.checksState || '', m: p.mergeability === 'conflicting' ? 1 : 0, rv: p.viewerReviewRequested ? 1 : 0,
    }));
}
(async () => { for (;;) { try { await pollPrs(); } catch (e) { console.error('prs:', e.message); } await new Promise((r) => setTimeout(r, 60000)); } })();

// The last messages of one chat, as plain text, for the device's detail view. A projection can be
// large, so it is fetched again only when the chat has changed.
const detailCache = new Map(); // id -> { stamp, detail }
const plain = (t) => t
  .replace(/```[\s\S]*?```/g, '[code]')
  .replace(/!?\[([^\]]*)\]\([^)]*\)/g, '$1')
  .replace(/`([^`]*)`/g, '$1')
  .replace(/\*\*|__|^#+\s*/gm, '')
  .replace(/\n{3,}/g, '\n\n')
  .trim();
async function detailOf(id) {
  const live = liveThreads.find((t) => t.id === id);
  const stamp = live?.updatedAt || '';
  const hit = detailCache.get(id);
  if (hit && stamp && hit.stamp === stamp) return { ...hit.detail, st: live.status };
  const v = await rpc('orchestration.getThreadProjection', { threadId: id }, 20000);
  const m = [];
  let budget = 1400; // characters: keeps the JSON line well inside the device's buffers
  for (const msg of [...v.messages].reverse()) {
    if (msg.role !== 'user' && msg.role !== 'assistant') continue;
    let text = plain(msg.text || '');
    if (!text) continue;
    const chars = [...text];
    const cap = Math.min(500, budget);
    if (chars.length > cap) text = chars.slice(0, cap - 1).join('') + '…';
    m.unshift([msg.role === 'user' ? 'u' : 'a', text]);
    budget -= Math.min(chars.length, cap);
    if (budget < 40 || m.length >= 12) break;
  }
  const detail = { id, t: [...(v.thread?.title || live?.title || '')].slice(0, 60).join(''), st: live?.status || '', m };
  detailCache.set(id, { stamp, detail });
  if (detailCache.size > 16) detailCache.delete(detailCache.keys().next().value);
  return detail;
}
const threadById = (id) => (id && liveThreads.find((t) => t.id === id)) || undefined;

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
  if (u.pathname === '/state') return send({ ...slim(state), updatedAt: state.updatedAt });
  if (u.pathname === '/thread') {
    const tid = u.searchParams.get('id') || '';
    return send({ detail: await detailOf(tid).catch((e) => ({ id: tid, err: String(e.message || e).slice(0, 60) })) });
  }
  if (u.pathname === '/voice/target') { setTarget(u.searchParams.get('id') || 'latest'); return send({ threads: threadsOut(), target: targetMode, voice: voiceOut() }); }
  if (u.pathname === '/voice' && req.method === 'POST') {
    const chunks = [];
    for await (const c of req) chunks.push(c);
    return send({ voice: await voice.handleAudio(Buffer.concat(chunks), threadById(u.searchParams.get('to'))).then(() => voiceOut()) });
  }
  const id = Number(u.searchParams.get('id'));
  if (u.pathname === '/voice/send') return send({ voice: await voice.confirm(id, u.searchParams.get('mode') || 'auto').then(() => voiceOut()) });
  if (u.pathname === '/voice/cancel') { voice.cancel(id); return send({ voice: voiceOut() }); }
  res.writeHead(404).end();
}).listen(PORT, '0.0.0.0', () => {
  console.log(`bridge on :${PORT} (key in .bridge-key)`);
  // Paste one of these into the device's Wi-Fi setup form (hold PWR -> Wi-Fi setup).
  for (const addrs of Object.values(os.networkInterfaces()))
    for (const a of addrs || []) if (a.family === 'IPv4' && !a.internal) console.log(`device URL: http://${a.address}:${PORT}/state?key=${key}`);
});

const voice = createVoice({
  t3: T3, token, getTarget: resolveTarget, getTemplate: () => liveThreads[0] || null,
  onChange: () => pushSerial(), onCreated: (threadId) => setTarget(threadId),
});
const threadsOut = () => liveThreads.slice(0, 8).map((t) => ({ id: t.id, t: [...t.title].slice(0, 36).join(''), r: isRunning(t) ? 1 : 0 }));
function setTarget(id) {
  targetMode = id && id !== 'latest' ? id : 'latest'; // 'new' passes through
  try { fs.writeFileSync(TARGET_FILE, targetMode); } catch {}
  voice.retarget(resolveTarget());
  pushSerial();
}
const voiceOut = () => (voice.state.id ? { id: voice.state.id, st: voice.state.st, text: voice.state.text.length > 480 ? voice.state.text.slice(0, 479) + '…' : voice.state.text, to: voice.state.to, run: voice.state.run, err: voice.state.err } : undefined);

// Drop fields the firmware ignores so a line stays small.
const slim = (s) => ({ ok: s.ok, activity: s.activity, voice: voiceOut(), threads: threadsOut(), target: targetMode, prs, providers: s.providers.map((p) => ({ name: p.name, windows: p.windows.map((w) => ({ label: w.label, used: w.used, resetIn: w.resetIn })) })) });

// Dev mode: `node bridge.mjs --serial /dev/cu.usbmodemXXXX` pushes one JSON line every 3s over USB.
let pushSerial = () => {};
const si = process.argv.indexOf('--serial');
if (si > 0) {
  const dev = process.argv[si + 1];
  let fd = null;
  let rbuf = Buffer.alloc(0);
  let reader = null;
  let upload = null; // { total, n, chunks: Map(seq -> Buffer), lastMs, rounds }
  let pending = null; // chunk header waiting for its payload: { seq, len, hash }
  const drop = () => {
    if (reader) { try { reader.kill(); } catch {} reader = null; }
    if (fd !== null) { try { fs.closeSync(fd); } catch {} fd = null; }
    rbuf = Buffer.alloc(0); upload = null; pending = null;
  };
  const reply = (line) => { if (fd !== null) { try { fs.writeSync(fd, line + '\n'); } catch { drop(); } } };
  const fnv1a = (buf) => { let h = 0x811c9dc5; for (const b of buf) { h ^= b; h = Math.imul(h, 0x01000193) >>> 0; } return h >>> 0; };

  // Device -> bridge:
  //   "@@VOICE <bytes> [thread id]"        start of a recording (16 kHz int16 PCM); with an id it
  //                                        goes to that chat instead of the chosen one
  //   "@@C <seq> <len> <fnv1a hex>" + data  one 1 KB chunk
  //   "@@END <chunks>"                     all chunks sent; we answer "@@RESEND <seq...>" or "@@GOT"
  //   "@@SEND <id> [steer|queue]", "@@CANCEL <id>", "@@TARGET <thread id|latest|new>"
  //   "@@DETAIL <thread id>"               we answer with a {"detail": ...} line
  // USB serial occasionally loses a few bytes; a damaged chunk fails its hash and is asked for again.
  const CHUNK = 1024;
  const finishIfComplete = () => {
    if (!upload) return true;
    const missing = [];
    for (let i = 0; i < upload.n; i++) if (!upload.chunks.has(i)) missing.push(i);
    if (!missing.length) {
      const parts = [];
      for (let i = 0; i < upload.n; i++) parts.push(upload.chunks.get(i));
      const pcm = Buffer.concat(parts).subarray(0, upload.total);
      const to = upload.to;
      upload = null;
      reply('@@GOT');
      voice.handleAudio(Buffer.from(pcm), threadById(to));
      return true;
    }
    if (++upload.rounds > 5) {
      voice.log(`upload failed: ${missing.length} chunks still missing`);
      upload = null;
      voice.fail('upload incomplete, try again');
      return true;
    }
    voice.log(`asking again for ${missing.length} chunk(s)`);
    upload.lastMs = Date.now();
    reply(`@@RESEND ${missing.slice(0, 120).join(' ')}`);
    return false;
  };
  const parse = () => {
    for (;;) {
      if (pending) {
        if (rbuf.length < pending.len) return;
        const data = rbuf.subarray(0, pending.len);
        rbuf = rbuf.subarray(pending.len);
        const testDrop = Number(process.env.BRIDGE_TEST_DROP || 0) > Math.random(); // exercise the re-request path
        if (!testDrop && upload && pending.seq < upload.n && fnv1a(data) === pending.hash) upload.chunks.set(pending.seq, Buffer.from(data));
        pending = null;
        continue;
      }
      const nl = rbuf.indexOf(10);
      if (nl < 0) { if (rbuf.length > 65536) rbuf = rbuf.subarray(rbuf.length - 1024); return; }
      let line = rbuf.subarray(0, nl).toString('latin1');
      rbuf = rbuf.subarray(nl + 1);
      const at = line.lastIndexOf('@@'); // resync: a header may follow the remains of a damaged chunk
      if (at < 0) continue;
      line = line.slice(at).trim();
      if (process.env.BRIDGE_DEBUG && !line.startsWith('@@C ')) console.log('line:', line.slice(0, 60));
      const f = line.split(' ');
      if (f[0] === '@@VOICE') {
        const total = Number(f[1]);
        if (total > 0 && total <= 4_000_000) upload = { total, n: Math.ceil(total / CHUNK), chunks: new Map(), lastMs: Date.now(), rounds: 0, to: f[2] };
      } else if (f[0] === '@@C') {
        const len = Number(f[2]);
        if (upload && len > 0 && len <= 4096) { pending = { seq: Number(f[1]), len, hash: parseInt(f[3], 16) >>> 0 }; upload.lastMs = Date.now(); }
      } else if (f[0] === '@@END') {
        finishIfComplete();
      } else if (f[0] === '@@SEND') voice.confirm(Number(f[1]), f[2] || 'auto');
      else if (f[0] === '@@CANCEL') voice.cancel(Number(f[1]));
      else if (f[0] === '@@TARGET') setTarget((f[1] || '').trim());
      else if (f[0] === '@@DETAIL') detailOf((f[1] || '').trim()).then((detail) => reply(JSON.stringify({ detail })), (e) => reply(JSON.stringify({ detail: { id: f[1], err: String(e.message || e).slice(0, 60) } })));
    }
  };
  const onData = (chunk) => {
    rbuf = rbuf.length ? Buffer.concat([rbuf, chunk]) : chunk;
    parse();
  };

  // macOS keeps only ~1 KB of unread tty input and silently discards the rest, and Node's fs reads
  // are too bursty to keep up with a 1 MB/s USB stream. A `cat` child reads the tty in a tight loop
  // and hands us a pipe (64 KB, with back-pressure) instead.
  const open = () => {
    try {
      execFileSync('stty', ['-f', dev, '115200', 'raw', '-echo', '-hupcl'], { stdio: 'ignore' });
      fd = fs.openSync(dev, 'w');
      reader = spawn('cat', [dev], { stdio: ['ignore', 'pipe', 'ignore'] });
      reader.stdout.on('data', onData);
      reader.on('exit', () => { reader = null; drop(); });
      console.log(`serial -> ${dev}`);
    } catch { drop(); }
  };
  pushSerial = () => { if (fd === null || process.env.BRIDGE_NO_PUSH) return; try { fs.writeSync(fd, JSON.stringify(slim(state)) + '\n'); } catch { drop(); } };
  // If the end marker or chunks stop coming, ask for whatever is still missing.
  setInterval(() => {
    if (upload && Date.now() - upload.lastMs > 2000) { pending = null; finishIfComplete(); }
  }, 300);
  open();
  // The board re-enumerates when it resets or is re-flashed; keep retrying instead of exiting.
  setInterval(() => (fd === null ? open() : pushSerial()), 3000);
}
