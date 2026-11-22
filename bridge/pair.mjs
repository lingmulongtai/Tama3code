// Gets the bridge its own T3 access token on this machine: mints a short-lived pairing token
// with the local `t3` CLI and exchanges it for a 30-day access token saved in .token.json.
// Run it once by hand (`node pair.mjs`); bridge.mjs calls it again before the token expires.
import fs from 'node:fs';
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

export const TOKEN_FILE = new URL('.token.json', import.meta.url);
const SCOPES = ['orchestration:read', 'orchestration:operate'];

export async function pair(t3 = process.env.T3_URL || 'http://127.0.0.1:3773') {
  const args = ['auth', 'pairing', 'create', '--json', '--ttl', '5m', '--label', 'tamacode-bridge'];
  for (const s of SCOPES) args.push('--scope', s);
  // On Windows `t3` is a .cmd shim, which only runs through a shell, so no argument may contain spaces.
  const out = execFileSync('t3', args, { encoding: 'utf8', shell: process.platform === 'win32' });
  const { credential } = JSON.parse(out.slice(out.indexOf('{')));
  const r = await fetch(`${t3}/oauth/token`, {
    method: 'POST',
    body: new URLSearchParams({
      grant_type: 'urn:ietf:params:oauth:grant-type:token-exchange',
      subject_token: credential,
      subject_token_type: 'urn:t3:params:oauth:token-type:environment-bootstrap',
      requested_token_type: 'urn:ietf:params:oauth:token-type:access_token',
      scope: SCOPES.join(' '),
      client_label: 'tamacode bridge',
      client_device_type: 'bot',
    }),
  });
  const j = await r.json().catch(() => ({}));
  if (!r.ok || !j.access_token) throw new Error(`token exchange failed: ${j.error || r.status}`);
  fs.writeFileSync(TOKEN_FILE, JSON.stringify({ ...j, obtainedAt: Date.now() }), { mode: 0o600 });
  return j;
}

// Milliseconds until the saved token should be renewed (a week before it expires); 0 = now.
export function renewIn() {
  try {
    const j = JSON.parse(fs.readFileSync(TOKEN_FILE, 'utf8'));
    const since = j.obtainedAt || fs.statSync(TOKEN_FILE).mtimeMs;
    return Math.max(0, since + (j.expires_in || 0) * 1000 - 7 * 864e5 - Date.now());
  } catch {
    return 0;
  }
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  const j = await pair();
  console.log(`saved .token.json (${j.scope}, valid ${Math.round(j.expires_in / 86400)} days)`);
}
