// ezCater catering orders (from signed ezCater notifications). Text goes in with textContent only; no AI.
(() => {
  const el = (id) => document.getElementById(id);
  const node = (tag, text, className) => { const n = document.createElement(tag); if (text !== undefined) n.textContent = text; if (className) n.className = className; return n; };
  const money = (n) => (Number.isFinite(n) ? n.toLocaleString('en-US', { style: 'currency', currency: 'USD' }) : '—');
  const time = (s) => { const d = new Date(s); return isNaN(d) ? 'time unknown' : d.toLocaleTimeString('en-US', { timeZone: 'America/New_York', hour: 'numeric', minute: '2-digit' }); };
  const label = { accepted: 'Accepted', submitted: 'Awaiting acceptance', cancelled: 'Cancelled', rejected: 'Rejected', uncancelled: 'Reinstated', relish_finalized: 'Finalized' };
  let timer;
  function ticket(o, open) {
    const d = node('details', undefined, 'order-ticket ez-ticket'); d.dataset.orderId = o.id || ''; d.open = open;
    d.addEventListener('toggle', () => (d.open ? openEz.add(o.id) : openEz.delete(o.id)));
    const s = node('summary'), who = node('div', undefined, 'ticket-identity'), size = node('div', undefined, 'ticket-size');
    const num = node('span', `Order ${o.number ? '#' + o.number : ''}`.trim() + ' ', 'ticket-number'); num.append(node('span', 'ezCater', 'source-tag'));
    who.append(num,
      node('span', `Ready ${time(o.handoffAt || o.eventAt)}${o.headcount ? ` · ${o.headcount} people` : ''}${o.orderType ? ` · ${o.orderType}` : ''}`, 'sub'));
    const items = (o.items || []).reduce((a, i) => a + (Number.isFinite(i.quantity) ? i.quantity : 0), 0);
    size.append(node('strong', money(o.total)), node('span', `${items || '—'} items`, 'sub'));
    s.append(who, size);
    const status = label[o.lastEvent] || label[o.status] || o.status;
    if (status && status !== 'Accepted') s.append(node('span', status, 'order-status'));
    const c = node('div', undefined, 'ticket-content'), t = node('table'), head = node('thead'), hr = node('tr'), body = node('tbody');
    for (const h of ['Qty', 'Item', 'Amount']) { const th = node('th', h); th.scope = 'col'; hr.append(th); }
    head.append(hr);
    for (const i of o.items || []) {
      const tr = node('tr'), name = node('td'); name.append(node('span', i.name || 'Item', 'ticket-item-name'));
      for (const m of i.customizations || []) name.append(node('div', `${Number.isFinite(m.quantity) && m.quantity > 1 ? m.quantity + ' × ' : ''}${m.name || 'Option'}`, 'ticket-modifier'));
      tr.append(node('td', Number.isFinite(i.quantity) ? String(i.quantity) : '—'), name, node('td', money(i.total))); body.append(tr);
    }
    t.append(head, body); const wrap = node('div', undefined, 'table-wrap'); wrap.append(t); c.append(wrap);
    const dl = node('dl', undefined, 'ticket-totals');
    const rows = [['Subtotal', o.subtotal], ...(o.fees || []).map((f) => [f.name || 'Fee', f.amount]), ['Tax', o.tax], ['Tip', o.tip], ['Customer total', o.total]];
    for (const [k, v] of rows) dl.append(node('dt', k), node('dd', money(v)));
    c.append(dl, node('p', 'Amounts as sent by ezCater; may change before the event.', 'ticket-fineprint'));
    d.append(s, c); return d;
  }
  // ezCater orders go into the Booked orders list, under the matching day, in time order, tagged "ezCater".
  // They are not added to the Toast counts above (the same order may also be keyed into Toast).
  const etDay = (ms) => new Date(ms).toLocaleDateString('en-CA', { timeZone: 'America/New_York' });
  const plus = (d, n) => { const x = new Date(`${d}T12:00:00Z`); x.setUTCDate(x.getUTCDate() + n); return x.toISOString().slice(0, 10); };
  const heading = (d) => new Date(`${d}T12:00:00Z`).toLocaleDateString('en-US', { timeZone: 'UTC', weekday: 'short', month: 'short', day: 'numeric' });
  const openEz = new Set();
  let latest = null;
  window.placeEzCater = () => {
    const list = el('future-order-list'); if (!list) return;
    list.querySelectorAll('.ez-ticket, .day-heading.ez-only').forEach((n) => n.remove());
    if (!latest || !latest.enabled) return;
    const today = etDay(Date.now()), last = plus(today, 7);
    for (const o of latest.orders || []) {
      const at = new Date(o.handoffAt || o.eventAt).getTime(); if (!Number.isFinite(at)) continue;
      const key = etDay(at); if (key < today || key > last) continue;
      const headings = [...list.querySelectorAll('.day-heading')];
      let h = headings.find((x) => x.dataset.day === key);
      if (!h) {
        h = node('h3', key === today ? `Today · ${heading(key)}` : heading(key), 'day-heading ez-only'); h.dataset.day = key;
        const after = headings.find((x) => x.dataset.day > key);
        list.insertBefore(h, after || null);
      }
      const t = ticket(o, openEz.has(o.id)); t.dataset.at = String(at);
      let next = h.nextElementSibling;
      while (next && !next.classList.contains('day-heading') && !(Number(next.dataset.at) > at)) next = next.nextElementSibling;
      list.insertBefore(t, next);
    }
    if (list.querySelector('.ez-ticket')) el('future-empty').hidden = true;
  };
  async function load() {
    try {
      const r = await fetch('/api/ezcater');
      if (r.status === 401) { location.reload(); return; }
      if (!r.ok) throw new Error();
      latest = await r.json();
      window.placeEzCater();
      document.dispatchEvent(new CustomEvent('ezcater-loaded', { detail: latest }));
      el('ez-notice').textContent = latest.enabled && latest.warning ? `ezCater: ${latest.warning}` : '';
      el('ez-notice').hidden = !el('ez-notice').textContent;
    } catch {
      el('ez-notice').textContent = 'Could not refresh ezCater orders. Trying again in a minute.'; el('ez-notice').hidden = false;
    } finally { timer = setTimeout(load, 60000); }
  }
  addEventListener('pagehide', () => clearTimeout(timer));
  load();
})();
