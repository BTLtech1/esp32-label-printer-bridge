// BTL Print Bridge: printer language reports.
// A bridge page sends { vid, pid, lang, name, fw } when its owner taps "Share" after a test label printed.
// No accounts and no personal data: the sender's IP address is only used, hashed with a secret salt, to
// stop one person counting twice or flooding the list. It is never stored as is.
// GET /printers.json returns the tallies; a weekly GitHub Action reads them and proposes new known printers.

const CORS = {
  'Access-Control-Allow-Origin': '*',
  'Access-Control-Allow-Methods': 'GET, POST, OPTIONS',
  'Access-Control-Allow-Headers': 'Content-Type',
};
const DAILY_LIMIT = 20;              // reports per sender per day
const REMEMBER_SENDER = 60 * 86400;  // one vote per sender per printer, for 60 days

const json = (obj, status = 200) =>
  new Response(JSON.stringify(obj, null, 1), { status, headers: { 'Content-Type': 'application/json', 'Cache-Control': 'no-store', ...CORS } });

async function sha(text) {
  const d = await crypto.subtle.digest('SHA-256', new TextEncoder().encode(text));
  return [...new Uint8Array(d)].slice(0, 12).map(b => b.toString(16).padStart(2, '0')).join('');
}

function clean(body) {
  const hex = v => typeof v === 'string' && /^[0-9a-fA-F]{4}$/.test(v) ? v.toLowerCase() : null;
  const vid = hex(body.vid), pid = hex(body.pid);
  const lang = body.lang === 'zpl' || body.lang === 'tspl' ? body.lang : null;
  if (!vid || !pid || !lang || vid === '0000') return null;
  const name = String(body.name || '').replace(/[^\x20-\x7e]/g, '').replace(/[<>"'&]/g, '').trim().slice(0, 40);
  const fw = String(body.fw || '').replace(/[^0-9A-Za-z.\-]/g, '').slice(0, 24);
  return { vid, pid, lang, name, fw };
}

async function report(request, env) {
  let body;
  try { body = await request.json(); } catch { return json({ ok: false, error: 'bad request' }, 400); }
  const r = clean(body || {});
  if (!r) return json({ ok: false, error: 'bad request' }, 400);

  const ip = request.headers.get('CF-Connecting-IP') || 'unknown';
  const who = await sha((env.SALT || 'btl-print-bridge') + '|' + ip);
  const day = new Date().toISOString().slice(0, 10);

  const rlKey = `rl:${day}:${who}`;
  const used = parseInt(await env.REPORTS.get(rlKey) || '0', 10);
  if (used >= DAILY_LIMIT) return json({ ok: false, error: 'too many reports today' }, 429);
  await env.REPORTS.put(rlKey, String(used + 1), { expirationTtl: 2 * 86400 });

  const id = `${r.vid}:${r.pid}`;
  const voteKey = `v:${id}:${who}`;
  const before = await env.REPORTS.get(voteKey);         // this sender's earlier answer for this printer
  const pKey = `p:${id}`;
  const p = JSON.parse(await env.REPORTS.get(pKey) || 'null') || { vid: r.vid, pid: r.pid, names: {}, zpl: 0, tspl: 0, first: day };
  if (before !== r.lang) {
    if (before === 'zpl' || before === 'tspl') p[before] = Math.max(0, p[before] - 1);   // changed their mind
    p[r.lang] += 1;
  }
  if (r.name) p.names[r.name] = (p.names[r.name] || 0) + (before ? 0 : 1);
  const names = Object.entries(p.names).sort((a, b) => b[1] - a[1]).slice(0, 5);
  p.names = Object.fromEntries(names);
  p.last = day;
  if (r.fw) p.fw = r.fw;
  await env.REPORTS.put(pKey, JSON.stringify(p));
  await env.REPORTS.put(voteKey, r.lang, { expirationTtl: REMEMBER_SENDER });
  return json({ ok: true });
}

async function list(env) {
  const printers = [];
  let cursor;
  do {
    const page = await env.REPORTS.list({ prefix: 'p:', cursor });
    for (const k of page.keys) {
      const p = JSON.parse(await env.REPORTS.get(k.name) || 'null');
      if (p) printers.push(p);
    }
    cursor = page.list_complete ? null : page.cursor;
  } while (cursor);
  printers.sort((a, b) => (b.zpl + b.tspl) - (a.zpl + a.tspl));
  return json({ printers });
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    if (request.method === 'OPTIONS') return new Response(null, { status: 204, headers: CORS });
    if (url.pathname === '/report' && request.method === 'POST') return report(request, env);
    if (url.pathname === '/printers.json' && request.method === 'GET') return list(env);
    if (url.pathname === '/') return new Response('BTL Print Bridge printer reports. See /printers.json\n', { headers: { 'Content-Type': 'text/plain', ...CORS } });
    return json({ ok: false, error: 'not found' }, 404);
  },
};
