// Galla's managers' site (runs on the tablet, loopback only, behind Caddy + archpad-auth). No dependencies.
// Shows a saved sales summary (data/summary.json, schema tony.verified.v1) and passes questions to Manager Tony through a
// private link (127.0.0.1:8791). TONY_KEY comes from /etc/gallas-managers.env; without it the chat is off.
import crypto from 'node:crypto';
import http from 'node:http';
import fs from 'node:fs';
import path from 'node:path';

const DIR = import.meta.dirname, PORT = Number(process.env.PORT || 3020);
const DATA = process.env.DATA_FILE || path.join(DIR, 'data', 'summary.json');
const FILES = {
  '/assets/gallas-logo.png': ['assets/gallas-logo.png', 'image/png'],
  '/assets/gallas-buffalo.png': ['assets/gallas-buffalo.png', 'image/png'],
  '/assets/gallas-table.jpg': ['assets/gallas-table.jpg', 'image/jpeg'],
  '/': ['index.html', 'text/html; charset=utf-8'], '/tony': ['tony.html', 'text/html; charset=utf-8'],
  '/app.js': ['app.js', 'text/javascript; charset=utf-8'], '/tony.js': ['tony.js', 'text/javascript; charset=utf-8'],
  '/style.css': ['style.css', 'text/css; charset=utf-8'],
  '/upcoming.js': ['upcoming.js', 'text/javascript; charset=utf-8'],
  '/events.js': ['events.js', 'text/javascript; charset=utf-8'],
  '/morning.js': ['morning.js', 'text/javascript; charset=utf-8'],
  '/ezcater.js': ['ezcater.js', 'text/javascript; charset=utf-8'],
};
const HEAD = {
  'Cache-Control': 'private, no-store', 'X-Content-Type-Options': 'nosniff', 'Referrer-Policy': 'same-origin',
  'Content-Security-Policy': "default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; img-src 'self'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'",
};
const send = (res, code, obj) => { res.writeHead(code, { ...HEAD, 'Content-Type': 'application/json' }); res.end(JSON.stringify(obj)); };
const num = (v) => (Number.isFinite(v) ? v : null);
const str = (v, n = 200) => (typeof v === 'string' ? v.slice(0, n) : null);
// A real calendar date only: 2026-13-40 has the right shape but is not a day.
const ymd = (v) => (typeof v === 'string' && /^\d{4}-\d{2}-\d{2}$/.test(v) && !isNaN(Date.parse(`${v}T00:00:00Z`)) && new Date(`${v}T00:00:00Z`).toISOString().slice(0, 10) === v ? v : null);

const obj = (v) => (v && typeof v === 'object' && !Array.isArray(v) ? v : null);
const int = (v, lo, hi) => (Number.isInteger(v) && v >= lo && v <= hi ? v : null);
const ym = (v) => (typeof v === 'string' && /^\d{4}-(0[1-9]|1[0-2])$/.test(v) ? v : null);

// Today's single estimate: Tony's model forecast (or same-weekday median) with any measured weather factor applied.
function forecastView(f) {
  f = obj(f); if (!f) return null;
  return { businessDate: ymd(f.business_date), source: ['model', 'same_weekdays'].includes(f.source) ? f.source : null,
    basis: str(f.basis, 60), mid: num(f.mid), low: num(f.low), high: num(f.high), unadjustedMid: num(f.unadjusted_mid),
    weatherApplied: f.weather_applied === true, weatherReason: str(f.weather_reason, 160) };
}

// Morning view: aggregates only (dates, dollar totals, counts, weather), never orders or people.
function morningView(m) {
  m = obj(m); if (!m) return null;
  const y = obj(m.yesterday), b = obj(m.baseline), p = obj(m.month_pace), w = obj(m.weather);
  const dates = (a) => (Array.isArray(a) ? a.map(ymd).filter(Boolean).slice(0, 31) : []);
  return {
    businessDate: ymd(m.business_date),
    yesterday: y ? { businessDate: ymd(y.business_date), netSales: num(y.net_sales), orders: num(y.orders),
      lastWeekDate: ymd(y.last_week_date), lastWeekNetSales: num(y.last_week_net_sales), usualNetSales: num(y.usual_net_sales) } : null,
    baseline: b ? { mid: num(b.mid), low: num(b.low), high: num(b.high), basis: str(b.basis, 60) } : null,
    hourlyShape: (Array.isArray(m.hourly_shape) ? m.hourly_shape : []).slice(0, 24).filter(obj)
      .map((h) => ({ hour: int(h.hour, 0, 23), share: num(h.share) })).filter((h) => h.hour !== null && h.share !== null),
    monthPace: p ? { month: ym(p.month), completedDays: int(p.completed_days, 0, 31), completedNetSales: num(p.completed_net_sales),
      completedMissing: dates(p.completed_missing), lastMonth: ym(p.last_month), prior4wkNetSales: num(p.prior_4wk_net_sales),
      prior4wkMissing: dates(p.prior_4wk_missing), lastMonthNetSales: num(p.last_month_net_sales),
      lastMonthComplete: p.last_month_complete === true, projectedNetSales: num(p.projected_net_sales) } : null,
    months: (Array.isArray(m.months) ? m.months : []).slice(-6).filter(obj).map((x) => ({ month: ym(x.month), netSales: num(x.net_sales),
      days: int(x.days, 0, 31), missingDays: int(x.missing_days, 0, 31), closedDays: int(x.closed_days, 0, 31), complete: x.complete === true })).filter((x) => x.month),
    weather: w ? { issuedAt: str(w.issued_at, 40), highF: num(w.high_f), lowF: num(w.low_f), maxRainPct: int(w.max_rain_pct, 0, 100),
      rainPeakHour: int(w.rain_peak_hour, 0, 23), note: str(w.note, 300),
      hours: (Array.isArray(w.hours) ? w.hours : []).slice(0, 24).filter(obj)
        .map((h) => ({ hour: int(h.hour, 0, 23), tempF: num(h.temp_f), rainPct: int(h.rain_pct, 0, 100) })).filter((h) => h.hour !== null) } : null,
  };
}

// Allowlist: only these fields ever leave the server, whatever else the file holds.
function summary(s) {
  if (!s) {
    if (!fs.existsSync(DATA)) return { ready: false };
    s = JSON.parse(fs.readFileSync(DATA, 'utf8'));
  }
  if (s.schema_version !== 'tony.verified.v1') throw new Error('unknown summary schema');
  const t = s.toast, c = s.clover, m = s.month, p = s.prediction;
  return {
    ready: true,
    feedWarning: str(s.feed_warning),
    generatedAt: str(s.generated_at, 40),
    toast: t ? { businessDate: str(t.business_date, 20), retrievedAt: str(t.retrieved_at, 40), netSales: num(t.net_sales), orders: num(t.orders) } : null,
    clover: (c?.recent_days || []).slice(0, 7).map((d) => ({ day: str(d.day, 20), orders: num(d.paid_orders), grossSales: num(d.gross_line_sales) })),
    // Month to date (actual sales) and today's prediction (an estimate) stay separate fields.
    month: m && typeof m === 'object' ? { start: ymd(m.start), through: ymd(m.through), netSales: num(m.net_sales), orders: num(m.orders),
      complete: m.complete === true, asOf: str(m.as_of, 40) } : null,
    prediction: p && typeof p === 'object' ? { businessDate: ymd(p.business_date), low: num(p.low), mid: num(p.mid), high: num(p.high),
      basis: str(p.basis, 200), createdAt: str(p.created_at, 40) } : null,
    forecastToday: forecastView(s.forecast_today),
    morning: morningView(s.morning),
    forecasts: (s.predictions || []).slice(0, 6).map((p) => ({ day: str(p.target_day, 20), metric: str(p.metric, 60), dimension: str(p.dimension, 60), value: num(p.value), low: num(p.low), high: num(p.high) })),
  };
}

const KEY = process.env.TONY_KEY || '', TONY_PORT = Number(process.env.TONY_PORT || 8791);
let salesCache = null, salesUntil = 0, salesPending = null;

function fetchSales(user) {
  return new Promise((resolve, reject) => {
    const r = http.get({ host: '127.0.0.1', port: TONY_PORT, path: '/summary', timeout: 25000,
      headers: { Authorization: `Bearer ${KEY}`, 'X-Manager': user } }, (x) => {
      let body = '';
      x.setEncoding('utf8');
      x.on('data', (chunk) => { body += chunk; if (body.length > 65536) x.destroy(new Error('summary too large')); });
      x.on('error', reject);
      x.on('end', () => {
        try {
          if (x.statusCode !== 200) throw new Error('summary unavailable');
          resolve(summary(JSON.parse(body)));
        } catch (e) { reject(e); }
      });
    });
    r.on('timeout', () => r.destroy(new Error('summary timeout')));
    r.on('error', reject);
  });
}

async function salesOverview(user) {
  if (!KEY) return summary();
  if (salesCache && Date.now() < salesUntil) return salesCache;
  if (!salesPending) {
    salesPending = fetchSales(user).then((s) => {
      salesCache = s; salesUntil = Date.now() + 60000; return s;
    }).catch(() => {
      const saved = salesCache || summary();
      return { ...saved, feedWarning: 'Sales connection is unavailable. Any numbers shown are from the last saved update.' };
    }).finally(() => { salesPending = null; });
  }
  return salesPending;
}

let upcomingCache = null, upcomingUntil = 0, upcomingPending = null;
function ticketView(order) {
  return { id: str(order.id, 24), number: str(order.number, 24), scheduledAt: str(order.scheduled_at, 40),
    status: ['FUTURE', 'APPROVED', 'NEEDS_APPROVAL'].includes(order.status) ? order.status : null,
    subtotal: num(order.subtotal), tax: num(order.tax), total: num(order.total), itemCount: num(order.item_count),
    itemsTruncated: order.items_truncated === true,
    items: (Array.isArray(order.items) ? order.items : []).slice(0, 100).filter((i) => i && typeof i === 'object').map((i) => ({
      name: str(i.name, 120), quantity: num(i.quantity), price: num(i.price),
      modifiers: (Array.isArray(i.modifiers) ? i.modifiers : []).slice(0, 40).filter((m) => m && typeof m === 'object')
        .map((m) => ({ name: str(m.name, 120), quantity: num(m.quantity), price: num(m.price) })),
    })),
  };
}
function upcomingOverview(user) {
  if (!KEY) return Promise.resolve({ ready: false, scanning: false, days: [], warning: 'The booking connection is not configured yet.' });
  if (upcomingCache && Date.now() < upcomingUntil) return Promise.resolve(upcomingCache);
  if (!upcomingPending) upcomingPending = new Promise((resolve, reject) => {
    const req = http.get({ host: '127.0.0.1', port: TONY_PORT, path: '/upcoming', timeout: 8000,
      headers: { Authorization: `Bearer ${KEY}`, 'X-Manager': user } }, (response) => {
      let body = '';
      response.setEncoding('utf8');
      response.on('data', (chunk) => { body += chunk; if (body.length > 2000000) response.destroy(new Error('too large')); });
      response.on('error', reject);
      response.on('end', () => {
        try {
          if (response.statusCode !== 200) throw new Error('unavailable');
          const data = JSON.parse(body);
          if (!Array.isArray(data.days)) throw new Error('invalid booking snapshot');
          resolve({ ready: data.ready === true, scanning: data.scanning === true,
            rangeStart: str(data.range_start, 10), rangeEnd: str(data.range_end, 10), lastScan: str(data.last_scan, 40), warning: str(data.warning),
            days: data.days.slice(0, 8).filter((d) => d && /^\d{4}-\d{2}-\d{2}$/.test(d.day)).map((d) => ({
              day: str(d.day, 10), today: d.today === true, orders: num(d.orders), observedOrders: num(d.observed_orders),
              bookedValue: num(d.booked_value), pending: num(d.pending), ordersOmitted: num(d.orders_omitted),
              orderList: (Array.isArray(d.order_list) ? d.order_list : []).slice(0, 40)
                .filter((o) => o && /^[a-f0-9]{24}$/.test(o.id)).map(ticketView),
              complete: d.complete === true, freshAt: str(d.fresh_at, 40),
            })) });
        } catch (e) { reject(e); }
      });
    });
    req.on('timeout', () => req.destroy(new Error('timeout')));
    req.on('error', reject);
  }).then((data) => { upcomingCache = data; upcomingUntil = Date.now() + 4000; return data; })
    .catch(() => ({ ...(upcomingCache || { ready: false, scanning: false, days: [] }), scanning: false,
      warning: 'The booking connection is unavailable. Any bookings shown are from the last saved update.' }))
    .finally(() => { upcomingPending = null; });
  return upcomingPending;
}

// Events from the Galla's sheet, read by Tony's PC; only a date and up to 200 characters of text per event leave this server.
let eventsCache = null, eventsUntil = 0, eventsPending = null;
function eventsOverview(user) {
  if (!KEY) return Promise.resolve({ ready: false, events: [], warning: 'The events connection is not configured yet.' });
  if (eventsCache && Date.now() < eventsUntil) return Promise.resolve(eventsCache);
  if (!eventsPending) eventsPending = new Promise((resolve, reject) => {
    const req = http.get({ host: '127.0.0.1', port: TONY_PORT, path: '/events?days=60', timeout: 15000,
      headers: { Authorization: `Bearer ${KEY}`, 'X-Manager': user } }, (response) => {
      let body = '';
      response.setEncoding('utf8');
      response.on('data', (chunk) => { body += chunk; if (body.length > 200000) response.destroy(new Error('too large')); });
      response.on('error', reject);
      response.on('end', () => {
        try {
          if (response.statusCode !== 200) throw new Error('unavailable');
          const data = JSON.parse(body);
          if (!Array.isArray(data.events)) throw new Error('invalid events');
          resolve({ ready: true, retrievedAt: str(data.retrieved_at, 40), warning: str(data.warning),
            events: data.events.filter((e) => e && ymd(e.date) && typeof e.text === 'string' && e.text.trim())
              .slice(0, 300).map((e) => ({ date: e.date, text: e.text.trim().slice(0, 200) })) });
        } catch (e) { reject(e); }
      });
    });
    req.on('timeout', () => req.destroy(new Error('timeout')));
    req.on('error', reject);
  }).then((data) => { eventsCache = data; eventsUntil = Date.now() + 5 * 60000; return data; })
    .catch(() => ({ ...(eventsCache || { ready: false, events: [] }),
      warning: 'The events connection is unavailable. Any events shown are from the last saved update.' }))
    .finally(() => { eventsPending = null; });
  return eventsPending;
}

const jobs = new Map(); // id -> { user, done, text, until }; answers can take minutes, so the page asks for them by id
setInterval(() => { for (const [k, j] of jobs) if (j.until < Date.now()) jobs.delete(k); }, 60e3).unref();

function askTony(user, text) {
  return new Promise((resolve, reject) => {
    const body = JSON.stringify({ text });
    const r = http.request({ host: '127.0.0.1', port: TONY_PORT, path: '/chat', method: 'POST', timeout: 360e3,
      headers: { 'Content-Type': 'application/json', 'Content-Length': Buffer.byteLength(body), Authorization: `Bearer ${KEY}`, 'X-Manager': user } }, (x) => {
      let b = '';
      x.setEncoding('utf8');
      x.on('data', (d) => { b += d; if (b.length > 200000) x.destroy(new Error('too long')); });
      x.on('error', reject);
      x.on('end', () => { try { if (x.statusCode !== 200) throw new Error(`tony ${x.statusCode}`); resolve(String(JSON.parse(b).text || '')); } catch (e) { reject(e); } });
    });
    r.on('timeout', () => r.destroy(new Error('timeout')));
    r.on('error', reject);
    r.end(body);
  });
}

async function startChat(q, res, user) {
  if (!KEY) { q.resume(); return send(res, 503, { error: 'Tony is not connected to this site yet.' }); }
  if ([...jobs.values()].some((j) => j.user === user && !j.done)) { q.resume(); return send(res, 429, { error: 'Tony is still working on your last question.' }); }
  const parts = [];
  let n = 0;
  for await (const c of q) { n += c.length; if (n > 16384) return send(res, 413, { error: 'That question is too long.' }); parts.push(c); }
  let text = '';
  try { text = String(JSON.parse(Buffer.concat(parts).toString('utf8')).text || '').trim(); } catch { /* answered below */ }
  if (!text || text.length > 2000) return send(res, 400, { error: 'Type a question of up to 2,000 characters.' });
  if (jobs.size > 500) return send(res, 503, { error: 'Busy. Try again in a minute.' });
  const id = crypto.randomUUID(), job = { user, done: false, text: '', ok: true, until: Date.now() + 15 * 60e3 };
  jobs.set(id, job);
  askTony(user, text).then((a) => { job.text = a; }, (e) => {
    console.error(e.code || e.message);
    job.ok = false; job.text = 'Tony is offline right now. Try again in a few minutes.';
  }).finally(() => { job.done = true; });
  send(res, 202, { id });
}

function readChat(res, user, id) {
  const j = jobs.get(id);
  if (!j || j.user !== user) return send(res, 404, { error: 'That question has expired. Please ask again.' });
  if (!j.done) return send(res, 200, { done: false });
  jobs.delete(id);
  send(res, 200, j.ok ? { done: true, answer: j.text } : { done: true, error: j.text });
}

// ezCater: signed webhooks are passed to Tony unopened; Tony checks ezCater's signature. Managers read a fixed projection.
function forwardWebhook(q, res) {
  const sig = String(q.headers['x-ezcater-signature'] || '');
  if (!KEY || !/^\d{9,12}\.[0-9a-f]{64}$/.test(sig)) { q.resume(); return send(res, 401, { received: false }); }
  const parts = []; let n = 0, tooBig = false;
  q.on('data', (c) => { n += c.length; if (n > 65536) { tooBig = true; q.destroy(); } else parts.push(c); });
  q.on('end', () => {
    if (tooBig) return;
    const body = Buffer.concat(parts);
    const r = http.request({ host: '127.0.0.1', port: TONY_PORT, path: '/ezcater/webhook', method: 'POST', timeout: 15000,
      headers: { 'Content-Type': 'application/json', 'Content-Length': body.length, Authorization: `Bearer ${KEY}`, 'X-Ezcater-Signature': sig } }, (x) => {
      x.resume();
      x.on('error', () => { if (!res.headersSent) send(res, 503, { received: false }); });
      // 503 makes ezCater retry later when Tony's PC is off; a bad signature stays 401.
      x.on('end', () => send(res, [200, 400, 401, 404].includes(x.statusCode) ? x.statusCode : 503, { received: x.statusCode === 200 }));
    });
    r.on('timeout', () => r.destroy(new Error('timeout')));
    r.on('error', () => { if (!res.headersSent) send(res, 503, { received: false }); });
    r.end(body);
  });
  q.on('error', () => {});
  q.on('close', () => { if (tooBig && !res.headersSent) send(res, 413, { received: false }); });
}

const money2 = (v) => (Number.isFinite(v) ? Math.round(v * 100) / 100 : null);
let ezCache = null, ezUntil = 0, ezPending = null;
function ezcaterOverview(user) {
  if (!KEY) return Promise.resolve({ enabled: false, orders: [], warning: 'ezCater is not connected yet.' });
  if (ezCache && Date.now() < ezUntil) return Promise.resolve(ezCache);
  if (!ezPending) ezPending = new Promise((resolve, reject) => {
    const req = http.get({ host: '127.0.0.1', port: TONY_PORT, path: '/ezcater/upcoming', timeout: 20000,
      headers: { Authorization: `Bearer ${KEY}`, 'X-Manager': user } }, (x) => {
      let b = ''; x.setEncoding('utf8');
      x.on('data', (d) => { b += d; if (b.length > 1000000) x.destroy(new Error('too long')); });
      x.on('error', reject);
      x.on('end', () => { try {
        if (x.statusCode !== 200) throw new Error(`tony ${x.statusCode}`);
        const d = JSON.parse(b);
        if (!Array.isArray(d.orders)) throw new Error('invalid');
        resolve({ enabled: d.enabled === true, warning: str(d.warning, 200), retrievedAt: str(d.retrieved_at, 40),
          orders: d.orders.slice(0, 60).filter((o) => o && typeof o === 'object').map((o) => ({
            id: str(o.id, 12), number: str(o.number, 30), status: str(o.status, 30), lastEvent: str(o.last_event, 30),
            eventAt: str(o.event_at, 40), handoffAt: str(o.handoff_at, 40), headcount: num(o.headcount), orderType: str(o.order_type, 30),
            subtotal: money2(o.subtotal), tax: money2(o.tax), tip: money2(o.tip), total: money2(o.customer_total),
            fees: (Array.isArray(o.fees) ? o.fees : []).slice(0, 20).map((f) => ({ name: str(f && f.name, 60), amount: money2(f && f.amount) })),
            items: (Array.isArray(o.items) ? o.items : []).slice(0, 80).map((i) => ({ name: str(i && i.name, 160), quantity: num(i && i.quantity), total: money2(i && i.total),
              customizations: (Array.isArray(i && i.customizations) ? i.customizations : []).slice(0, 30).map((c) => ({ name: str(c && c.name, 120), quantity: num(c && c.quantity) })) })),
          })) });
      } catch (e) { reject(e); } });
    });
    req.on('timeout', () => req.destroy(new Error('timeout')));
    req.on('error', reject);
  }).then((d) => { ezCache = d; ezUntil = Date.now() + 30000; return d; })
    .catch(() => ({ ...(ezCache || { enabled: true, orders: [] }), warning: 'ezCater orders are unavailable right now. Any shown are from the last update.' }))
    .finally(() => { ezPending = null; });
  return ezPending;
}

http.createServer((q, res) => {
  try {
    const u = new URL(q.url, 'http://x').pathname;
    if (u === '/api/health') return send(res, 200, { ok: true });
    // The one public path: Caddy lets only POST /webhooks/ezcater through without sign-in.
    if (u === '/webhooks/ezcater') return q.method === 'POST' ? forwardWebhook(q, res) : send(res, 405, { error: 'POST only' });
    // Who signed in: set by the gate (Caddy strips any value the browser sends).
    if (!q.headers['remote-user']) return send(res, 401, { error: 'sign in required' });
    if (u === '/api/me') return send(res, 200, { user: str(q.headers['remote-user'], 40) });
    if (u === '/api/summary' && q.method === 'GET') return void salesOverview(String(q.headers['remote-user']))
      .then((s) => send(res, 200, s)).catch(() => send(res, 503, { error: 'Sales overview is temporarily unavailable.' }));
    const user = String(q.headers['remote-user']);
    if (u === '/api/upcoming' && q.method === 'GET') return void upcomingOverview(user)
      .then((data) => send(res, 200, data)).catch(() => send(res, 503, { error: 'Bookings are temporarily unavailable.' }));
    if (u === '/api/ezcater' && q.method === 'GET') return void ezcaterOverview(user)
      .then((data) => send(res, 200, data)).catch(() => send(res, 503, { error: 'ezCater orders are temporarily unavailable.' }));
    if (u === '/api/events' && q.method === 'GET') return void eventsOverview(user)
      .then((data) => send(res, 200, data)).catch(() => send(res, 503, { error: 'Events are temporarily unavailable.' }));
    if (u === '/api/tony' && q.method === 'POST') return void startChat(q, res, user).catch((e) => { console.error(e.message); if (!res.headersSent) send(res, 500, { error: 'Something went wrong. Try again.' }); });
    if (u.startsWith('/api/tony/') && q.method === 'GET') return readChat(res, user, u.slice(10));
    const f = FILES[u];
    if (!f || !['GET', 'HEAD'].includes(q.method)) return send(res, 404, { error: 'not found' });
    // Only the logo and photos may be kept by the browser; pages and numbers never are.
    res.writeHead(200, { ...HEAD, 'Content-Type': f[1], ...(u.startsWith('/assets/') ? { 'Cache-Control': 'private, max-age=86400' } : {}) });
    res.end(q.method === 'HEAD' ? undefined : fs.readFileSync(path.join(DIR, 'public', f[0])));
  } catch (e) {
    console.error(e.message);
    if (!res.headersSent) send(res, 500, { error: 'Something went wrong. Try again in a minute.' });
  }
}).listen(PORT, '127.0.0.1', () => console.log(`managers' site on 127.0.0.1:${PORT}`));
