// All text goes in with textContent, so nothing from the data can run as code.
const $ = (id) => document.getElementById(id);
$('today').textContent = new Date().toLocaleDateString('en-US', { timeZone: 'America/New_York', weekday: 'long', month: 'long', day: 'numeric' });
const usd = (n, d = 0) => (n === null ? '–' : n.toLocaleString('en-US', { style: 'currency', currency: 'USD', minimumFractionDigits: d, maximumFractionDigits: d }));
const when = (s) => { const d = new Date(s); return s && !isNaN(d) ? d.toLocaleString('en-US', { timeZone: 'America/New_York', month: 'short', day: 'numeric', hour: 'numeric', minute: '2-digit' }) : 'unknown time'; };
// Business days are plain dates; noon UTC keeps them on the right day in Eastern time.
const day = (s) => { const d = new Date(`${s}T12:00:00Z`); return isNaN(d) ? s || '–' : d.toLocaleDateString('en-US', { timeZone: 'UTC', weekday: 'short', month: 'short', day: 'numeric' }); };
function row(body, cells) { const tr = document.createElement('tr'); for (const c of cells) { const td = document.createElement('td'); td.textContent = c; tr.append(td); } body.append(tr); }

// Month to date is actual Toast net sales. Today's forecast, yesterday and month pace are drawn by morning.js.
function monthAndForecast(s, today) {
  const m = s.month;
  if (m && m.netSales !== null) {
    $('month').textContent = usd(m.netSales);
    const span = m.start && m.through ? `${day(m.start)} – ${day(m.through)}` : 'This month';
    $('monthSub').textContent = `${span}${m.orders !== null ? ` · ${m.orders.toLocaleString('en-US')} orders` : ''} · today so far${m.complete ? '' : ' · partial'}`;
  } else { $('month').textContent = '—'; $('monthSub').textContent = 'Not available yet'; }
  if (window.renderMorning) window.renderMorning(s, today);
}

async function load() {
  try {
    const r = await fetch('/api/summary');
    if (r.status === 401) { location.reload(); return; }
    if (!r.ok) throw new Error();
    const s = await r.json();
    if (!s.ready) {
      for (const id of ['net', 'orders', 'avg', 'month', 'fcMid']) $(id).textContent = '—';
      if (window.renderMorning) window.renderMorning({}, '');
      $('netSub').textContent = 'Waiting for sales data'; $('ordersSub').textContent = 'Waiting for order data';
      $('monthSub').textContent = 'Waiting for sales data'; $('fcSub').textContent = 'Estimate, not actual sales';
      $('ahead').hidden = true;
      $('notice').classList.toggle('warn', Boolean(s.feedWarning));
      $('notice').textContent = s.feedWarning || 'Numbers will appear when the sales feed is connected.'; return;
    }
    const t = s.toast, today = new Date().toLocaleDateString('en-CA', { timeZone: 'America/New_York' });
    if (t) {
      const isToday = t.businessDate === today, age = (Date.now() - new Date(t.retrievedAt)) / 60000;
      $('cards').hidden = false;
      $('net').textContent = usd(t.netSales);
      $('netSub').textContent = `${isToday ? 'So far' : `${day(t.businessDate)}, not today`} · Toast`;
      $('orders').textContent = t.orders === null ? '–' : t.orders.toLocaleString('en-US');
      $('ordersSub').textContent = isToday ? 'So far' : day(t.businessDate);
      $('avg').textContent = t.netSales !== null && t.orders > 0 ? usd(t.netSales / t.orders, 2) : '–';
      const stale = !isToday || !(age >= 0 && age < 30) || Boolean(s.feedWarning);
      $('notice').textContent = `${s.feedWarning ? `${s.feedWarning} ` : stale ? 'These numbers may be out of date. ' : ''}Updated ${when(t.retrievedAt)}.`;
      $('notice').classList.toggle('warn', stale);
    } else {
      for (const id of ['net', 'orders', 'avg']) $(id).textContent = '—';
      $('netSub').textContent = 'Waiting for sales data'; $('ordersSub').textContent = 'Waiting for order data';
      $('notice').textContent = s.feedWarning || 'No Toast numbers saved yet.';
      $('notice').classList.toggle('warn', Boolean(s.feedWarning));
    }
    monthAndForecast(s, today);
    $('fc').replaceChildren();
    for (const f of s.forecasts) row($('fc'), [day(f.day), [f.metric, f.dimension].filter(Boolean).join(' · '), f.value ?? '–', f.low === null || f.high === null ? '–' : `${f.low} to ${f.high}`]);
    $('ahead').hidden = !s.forecasts.length;
  } catch { $('notice').textContent = 'Could not load the numbers. Trying again in a minute.'; $('notice').classList.add('warn'); }
}
const hour = Number(new Date().toLocaleString('en-US', { timeZone: 'America/New_York', hour: 'numeric', hour12: false })) % 24;
const greeting = hour < 12 ? 'Good morning' : hour < 17 ? 'Good afternoon' : 'Good evening';
$('hello').textContent = greeting;
fetch('/api/me').then((r) => r.json()).then((m) => { if (m.user) $('hello').textContent = `${greeting}, ${m.user.charAt(0).toUpperCase()}${m.user.slice(1)}`; }).catch(() => {});
load(); setInterval(load, 60000);
