// Upcoming events from the Galla's sheet: a short list plus a month calendar. Text goes in with textContent only.
(() => {
  const el = (id) => document.getElementById(id);
  const node = (tag, text, className) => { const n = document.createElement(tag); if (text !== undefined) n.textContent = text; if (className) n.className = className; return n; };
  const todayKey = () => new Date().toLocaleDateString('en-CA', { timeZone: 'America/New_York' });
  const label = (key, opts) => new Date(`${key}T12:00:00Z`).toLocaleDateString('en-US', { timeZone: 'UTC', ...opts });
  const pad = (n) => String(n).padStart(2, '0');
  let byDate = new Map(), shown = null, selected = null, timer;

  function list() {
    const today = todayKey(), box = el('events-list');
    const days = [...byDate.keys()].filter((k) => k >= today).sort();
    const out = [];
    let count = 0;
    for (const key of days) {
      if (count >= 10) break;
      const group = node('div', undefined, 'event-day');
      group.append(node('h3', key === today ? `Today · ${label(key, { weekday: 'short', month: 'short', day: 'numeric' })}` : label(key, { weekday: 'short', month: 'short', day: 'numeric' })));
      const ul = node('ul');
      for (const text of byDate.get(key)) { if (count >= 10) break; ul.append(node('li', text)); count++; }
      group.append(ul); out.push(group);
    }
    if (!out.length) out.push(node('p', 'No upcoming events on the sheet.', 'sub'));
    box.replaceChildren(...out);
  }

  function detail(key) {
    selected = key;
    const box = el('cal-detail'), events = byDate.get(key) || [];
    const items = [node('h4', label(key, { weekday: 'long', month: 'long', day: 'numeric' }))];
    if (events.length) { const ul = node('ul'); for (const t of events) ul.append(node('li', t)); items.push(ul); }
    else items.push(node('p', 'No events.', 'sub'));
    box.replaceChildren(...items);
    for (const b of el('cal-days').querySelectorAll('button')) b.setAttribute('aria-pressed', String(b.dataset.day === key));
  }

  function calendar() {
    const [y, m] = shown;
    const first = new Date(Date.UTC(y, m, 1)), count = new Date(Date.UTC(y, m + 1, 0)).getUTCDate(), today = todayKey();
    el('cal-title').textContent = first.toLocaleDateString('en-US', { timeZone: 'UTC', month: 'long', year: 'numeric' });
    const cells = [];
    for (let i = 0; i < first.getUTCDay(); i++) cells.push(node('span', '', 'cal-blank'));
    for (let d = 1; d <= count; d++) {
      const key = `${y}-${pad(m + 1)}-${pad(d)}`, n = (byDate.get(key) || []).length;
      const b = node('button', String(d), 'cal-day');
      b.type = 'button'; b.dataset.day = key;
      b.setAttribute('aria-label', `${label(key, { weekday: 'long', month: 'long', day: 'numeric' })}${n ? `, ${n} event${n === 1 ? '' : 's'}` : ', no events'}`);
      b.setAttribute('aria-pressed', String(key === selected));
      if (n) b.classList.add('has-events');
      if (key === today) { b.classList.add('today'); b.setAttribute('aria-current', 'date'); }
      if (key < today) b.classList.add('past');
      b.addEventListener('click', () => detail(key));
      cells.push(b);
    }
    el('cal-days').replaceChildren(...cells);
  }

  function move(step) { let [y, m] = shown; m += step; if (m < 0) { m = 11; y--; } if (m > 11) { m = 0; y++; } shown = [y, m]; calendar(); }

  async function load() {
    try {
      const r = await fetch('/api/events');
      if (r.status === 401) { location.reload(); return; }
      if (!r.ok) throw new Error();
      const data = await r.json();
      byDate = new Map();
      for (const e of data.events || []) {
        if (!/^\d{4}-\d{2}-\d{2}$/.test(e.date) || typeof e.text !== 'string') continue;
        if (!byDate.has(e.date)) byDate.set(e.date, []);
        byDate.get(e.date).push(e.text);
      }
      const when = data.retrievedAt && !isNaN(new Date(data.retrievedAt)) ? new Date(data.retrievedAt).toLocaleString('en-US', { timeZone: 'America/New_York', month: 'short', day: 'numeric', hour: 'numeric', minute: '2-digit' }) : null;
      el('events-notice').textContent = data.warning || (data.ready === false ? 'Events will appear when the sheet is connected.' : `From the Galla's events sheet${when ? ` · updated ${when}` : ''}. Tap a day to see its events.`);
      el('events-notice').classList.toggle('warn', Boolean(data.warning));
    } catch {
      el('events-notice').textContent = 'Could not load events. Trying again in a few minutes.';
      el('events-notice').classList.add('warn');
    }
    list(); calendar(); detail(selected || todayKey());
    timer = setTimeout(load, 5 * 60000);
  }

  const [y, m] = todayKey().split('-').map(Number);
  shown = [y, m - 1];
  el('cal-prev').addEventListener('click', () => move(-1));
  el('cal-next').addEventListener('click', () => move(1));
  addEventListener('pagehide', () => clearTimeout(timer));
  load();
})();
