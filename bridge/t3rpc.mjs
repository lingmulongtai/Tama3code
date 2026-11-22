// One request over T3's orchestration WebSocket (Effect RPC JSON): resolves with the value or throws.
export function createRpc(t3, token, log = () => {}) {
  return async function rpc(tag, payload, timeoutMs = 15000) {
    const r = await fetch(`${t3}/api/auth/websocket-ticket/rpc`, { method: 'POST', headers: { authorization: `Bearer ${token()}` } });
    if (!r.ok) throw new Error(`ticket ${r.status}`);
    const { ticket } = await r.json();
    const ws = new WebSocket(`${t3.replace('http', 'ws')}/ws?orchestrationProtocol=2&wsTicket=${encodeURIComponent(ticket)}`);
    await new Promise((res, rej) => { ws.onopen = res; ws.onerror = () => rej(new Error('ws error')); });
    try {
      const out = await new Promise((res, rej) => {
        const timer = setTimeout(() => rej(new Error(`${tag} timeout`)), timeoutMs);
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
  };
}
