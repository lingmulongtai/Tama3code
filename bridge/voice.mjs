// Voice input: 16 kHz mono int16 PCM from the device -> T3 speech-to-text -> (after on-device
// approval) a message in the chosen T3 chat, or a brand-new chat without a project.
import crypto from 'node:crypto';
import fs from 'node:fs';

const RUNNING = ['preparing', 'queued', 'starting', 'running', 'waiting'];
export const isRunning = (t) => !!t && RUNNING.includes(t.status);

export function createVoice({ t3, token, getTarget, getTemplate, onChange, onCreated }) {
  const LOG = new URL('./voice.log', import.meta.url);
  const log = (m) => { try { fs.appendFileSync(LOG, `${new Date().toISOString()} ${m}\n`); } catch {} };
  let seq = 0;
  let pending = null; // { id, text, target }
  let state = { id: 0, st: 'idle', text: '', to: '', run: 0, err: '' };

  const set = (patch) => {
    state = { ...state, ...patch };
    onChange?.(state);
    return state;
  };
  const describe = (t) => ({ to: t?.title || '', run: isRunning(t) ? 1 : 0 });

  // T3 wants: u32le options length + JSON options + float32 PCM (16 kHz mono).
  function encode(pcm16) {
    const n = pcm16.length >> 1;
    const f = new Float32Array(n);
    let peak = 1;
    for (let i = 0; i < n; i++) peak = Math.max(peak, Math.abs(pcm16.readInt16LE(i * 2)));
    const gain = Math.min(8, 0.9 * 32768 / peak); // the mic is quiet; lift it, never clip
    for (let i = 0; i < n; i++) f[i] = Math.max(-1, Math.min(1, (pcm16.readInt16LE(i * 2) * gain) / 32768));
    const opts = Buffer.from(JSON.stringify({
      speechLanguage: 'ja', speechTranslateToEnglish: false, speechCustomWords: [], speechRemoveFillerWords: false,
    }));
    const head = Buffer.alloc(4);
    head.writeUInt32LE(opts.length);
    return Buffer.concat([head, opts, Buffer.from(f.buffer)]);
  }

  async function transcribe(pcm16) {
    const r = await fetch(`${t3}/api/voice/transcribe`, {
      method: 'POST',
      headers: { authorization: `Bearer ${token()}`, 'content-type': 'application/octet-stream' },
      body: encode(pcm16),
    });
    const j = await r.json().catch(() => ({}));
    if (!r.ok) throw new Error(j.requiredScope ? 'token needs operate scope' : j.reason || j.code || `http ${r.status}`);
    return (j.text || '').trim();
  }

  // One request over the orchestration WebSocket; resolves with the value or throws.
  async function rpc(tag, payload) {
    const r = await fetch(`${t3}/api/auth/websocket-ticket/rpc`, { method: 'POST', headers: { authorization: `Bearer ${token()}` } });
    if (!r.ok) throw new Error(`ticket ${r.status}`);
    const { ticket } = await r.json();
    const ws = new WebSocket(`${t3.replace('http', 'ws')}/ws?orchestrationProtocol=2&wsTicket=${encodeURIComponent(ticket)}`);
    await new Promise((res, rej) => { ws.onopen = res; ws.onerror = () => rej(new Error('ws error')); });
    try {
      const out = await new Promise((res, rej) => {
        const timer = setTimeout(() => rej(new Error(`${tag} timeout`)), 15000);
        ws.onmessage = (e) => {
          const m = JSON.parse(String(e.data));
          if (m._tag === 'Exit' && m.requestId === '9') { clearTimeout(timer); res(m); }
        };
        ws.send(JSON.stringify({ _tag: 'Request', id: '9', tag, payload, headers: [] }));
      });
      if (out.exit?._tag !== 'Success') {
        log(`${tag} failed: ${JSON.stringify(out).slice(0, 400)}`);
        throw new Error('T3 rejected the request');
      }
      return out.exit.value;
    } finally {
      ws.close();
    }
  }

  // mode: 'steer' (redirect the running turn), 'queue' (run after it), anything else = start now.
  async function sendToThread(target, text, mode) {
    if (process.env.VOICE_DRY_RUN) { log(`[dry run] ${mode} -> ${target.id}: ${text}`); return target.id; }
    const running = isRunning(target);
    const dispatchMode = !running ? { type: 'start_immediately' }
      : mode === 'steer' && target.activeRunId ? { type: 'steer_active', targetRunId: target.activeRunId }
      : { type: 'queue_after_active' };
    await rpc('orchestration.dispatchCommand', {
      type: 'message.dispatch', commandId: crypto.randomUUID(), threadId: target.id, messageId: crypto.randomUUID(),
      text, attachments: [], createdBy: 'user', creationSource: 'mobile', dispatchMode,
    });
    return target.id;
  }

  // A new chat in T3's "No project" scratch project on this Mac, with the same model/settings as
  // the most recently used chat.
  async function launchNew(text) {
    const tpl = getTemplate();
    if (!tpl) throw new Error('no chat to copy settings from');
    if (process.env.VOICE_DRY_RUN) { log(`[dry run] new chat: ${text}`); return null; }
    const { projectId } = await rpc('projects.ensureScratch', {});
    const title = [...text.replace(/\s+/g, ' ')].slice(0, 40).join('') || 'Voice';
    const out = await rpc('orchestration.launchThread', {
      commandId: crypto.randomUUID(), creationSource: 'mobile', projectId, title, generateTitle: true,
      modelSelection: tpl.modelSelection, runtimeMode: tpl.runtimeMode, interactionMode: tpl.interactionMode,
      workspaceStrategy: { type: 'root' },
      initialMessage: { text, attachments: [] },
    });
    return out.threadId;
  }

  return {
    get state() { return state; },
    log,

    async handleAudio(pcm16) {
      const id = ++seq;
      if (process.env.VOICE_DEBUG_DIR) fs.writeFileSync(`${process.env.VOICE_DEBUG_DIR}/voice-${id}.pcm`, pcm16);
      pending = null;
      const target = getTarget();
      log(`audio ${pcm16.length} bytes (${(pcm16.length / 32000).toFixed(1)} s) -> ${target?.title || 'no target'}`);
      set({ id, st: 'transcribing', text: '', err: '', ...describe(target) });
      try {
        if (pcm16.length < 6400) throw new Error('too short');
        const t0 = Date.now();
        const text = await transcribe(pcm16);
        log(`transcribed in ${Date.now() - t0} ms: ${text.slice(0, 80)}`);
        if (!text) throw new Error('nothing heard');
        if (!target) throw new Error('no target chat');
        pending = { id, text, target };
        return set({ id, st: 'text', text, ...describe(target) });
      } catch (e) {
        log(`error: ${e.message || e}`);
        return set({ id, st: 'error', err: String(e.message || e).slice(0, 60) });
      }
    },

    // Used by the transport when an upload breaks.
    fail(msg) {
      log(`fail: ${msg}`);
      return set({ id: ++seq, st: 'error', text: '', err: msg });
    },

    async confirm(id, mode = 'auto') {
      if (!pending || pending.id !== id) return state;
      const p = pending;
      pending = null;
      log(`confirm (${mode}) -> ${p.target.title}`);
      set({ st: 'sending' });
      try {
        if (p.target.isNew) {
          const threadId = await launchNew(p.text);
          if (threadId) onCreated?.(threadId);
        } else {
          await sendToThread(p.target, p.text, mode);
        }
        log('sent');
        return set({ st: 'sent' });
      } catch (e) {
        return set({ st: 'error', err: String(e.message || e).slice(0, 60) });
      }
    },

    // The chat was changed on the device while a message waits for approval.
    retarget(target) {
      if (!pending || !target) return;
      pending.target = target;
      set(describe(target));
    },

    // The chosen chat started or stopped running while the text is on screen.
    refresh(target) {
      if (!pending || !target || pending.target.id !== target.id) return;
      pending.target = target;
      const d = describe(target);
      if (d.run !== state.run) set(d);
    },

    cancel(id) {
      if (pending && pending.id === id) pending = null;
      return set({ st: 'cancelled' });
    },
  };
}
