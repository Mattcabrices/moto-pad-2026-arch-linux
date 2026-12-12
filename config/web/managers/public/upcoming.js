// Scheduled tickets come directly from the existing booking lookup; no AI requests.
(() => {
  const el = (id) => document.getElementById(id);
  const date = (s) => new Date(`${s}T12:00:00Z`).toLocaleDateString('en-US', { timeZone: 'UTC', weekday: 'short', month: 'short', day: 'numeric' });
  const numeric = (n) => Number.isFinite(n) && n >= 0;
  const count = (n) => numeric(n) ? n.toLocaleString('en-US') : '—';
  const money = (n) => Number.isFinite(n) ? n.toLocaleString('en-US', { style: 'currency', currency: 'USD' }) : '—';
  const node = (tag, text, className) => { const n = document.createElement(tag); if (text !== undefined) n.textContent = text; if (className) n.className = className; return n; };
  let timer;
  function total(rows, field, fallback) {
    const values = rows.map((row) => numeric(row[field]) ? row[field] : row[fallback]).filter(numeric);
    return values.length ? values.reduce((a, b) => a + b, 0) : null;
  }
  function scheduled(order, day) {
    const when = new Date(order.scheduledAt);
    return order.scheduledAt && Number.isFinite(when.getTime()) ? when.toLocaleString('en-US', { timeZone: 'America/New_York', weekday: 'short', month: 'short', day: 'numeric', hour: 'numeric', minute: '2-digit' }) : `${date(day)} · time unavailable`;
  }
  // Under a day heading only the time is needed, unless the order falls on another calendar day.
  function time(order, day) {
    const when = new Date(order.scheduledAt);
    if (!order.scheduledAt || !Number.isFinite(when.getTime())) return 'Time unavailable';
    if (when.toLocaleDateString('en-CA', { timeZone: 'America/New_York' }) !== day) return scheduled(order, day);
    return when.toLocaleTimeString('en-US', { timeZone: 'America/New_York', hour: 'numeric', minute: '2-digit' });
  }
  function ticket(order, day, open) {
    const details = node('details', undefined, 'order-ticket'); details.dataset.orderId = order.id; details.open = open;
    const at = new Date(order.scheduledAt).getTime(); if (Number.isFinite(at)) details.dataset.at = String(at);
    const summary = node('summary');
    const identity = node('div', undefined, 'ticket-identity');
    identity.append(node('span', `Order ${order.number ? '#'+order.number : order.id.slice(0, 6).toUpperCase()}`, 'ticket-number'), node('span', time(order, day), 'sub'));
    const size = node('div', undefined, 'ticket-size');
    size.append(node('strong', money(order.total)), node('span', `${numeric(order.itemCount) ? count(order.itemCount)+(order.itemCount === 1 ? ' item' : ' items') : 'Items unknown'}`, 'sub'));
    summary.append(identity, size);
    if (order.status === 'NEEDS_APPROVAL') summary.append(node('span', 'Pending approval', 'order-status'));
    const content = node('div', undefined, 'ticket-content');
    const table = node('table'); const head = node('thead'), header = node('tr');
    for (const text of ['Qty', 'Item', 'Line amount']) { const th = node('th', text); th.scope = 'col'; header.append(th); }
    head.append(header); const body = node('tbody');
    for (const item of order.items || []) {
      const tr = node('tr'); const label = node('td'); label.append(node('span', item.name || 'Item', 'ticket-item-name'));
      for (const modifier of item.modifiers || []) label.append(node('div', `${numeric(modifier.quantity) ? count(modifier.quantity)+' × ' : ''}${modifier.name || 'Modifier'}${Number.isFinite(modifier.price) && modifier.price !== 0 ? ' · '+money(modifier.price) : ''}`, 'ticket-modifier'));
      tr.append(node('td', count(item.quantity)), label, node('td', money(item.price))); body.append(tr);
    }
    table.append(head, body); const wrap = node('div', undefined, 'table-wrap'); wrap.append(table); content.append(wrap);
    if (!order.items?.length) content.append(node('p', 'Item details are unavailable in this snapshot.', 'sub'));
    if (order.itemsTruncated) content.append(node('p', 'This large ticket has more items or modifiers than this preview can show.', 'notice warn'));
    const totals = node('dl', undefined, 'ticket-totals');
    for (const [label, amount] of [['Subtotal', order.subtotal], ['Tax', order.tax], ['Order total', order.total]]) totals.append(node('dt', label), node('dd', money(amount)));
    content.append(totals, node('p', 'Source snapshot · amounts may change before fulfillment. Line amounts are shown as supplied by Toast.', 'ticket-fineprint'));
    details.append(summary, content); return details;
  }
  async function load() {
    let again = 60000;
    try {
      const response = await fetch('/api/upcoming');
      if (response.status === 401) { location.reload(); return; }
      if (!response.ok) throw new Error();
      const data = await response.json(), rows = Array.isArray(data.days) ? data.days : [];
      if (data.scanning) again = 5000;
      document.dispatchEvent(new CustomEvent('bookings-loaded', { detail: data }));
      if (data.rangeStart && data.rangeEnd) el('future-range').textContent = `${date(data.rangeStart)} – ${date(data.rangeEnd)}`;
      const partial = rows.length < 8 || rows.some((row) => !row.complete || !numeric(row.orders) || row.ordersOmitted > 0);
      const valuePartial = partial || rows.some((row) => !Number.isFinite(row.bookedValue));
      el('future-orders').textContent = count(total(rows, 'orders', 'observedOrders'));
      el('future-value').textContent = money(total(rows, 'bookedValue', 'bookedValue'));
      el('future-pending').textContent = count(total(rows, 'pending', 'pending'));
      el('future-orders-note').textContent = partial ? 'Partial · more may be booked' : 'Scheduled';
      el('future-value-note').textContent = valuePartial ? 'Some amounts missing' : 'Includes tax';
      el('future-days').replaceChildren();
      const open = new Set([...el('future-order-list').querySelectorAll('details[open]')].map((d) => d.dataset.orderId));
      const focused = document.activeElement?.closest('.order-ticket')?.dataset.orderId;
      const tickets = [];
      for (const row of rows) {
        const tr = node('tr');
        for (const value of [date(row.day), count(row.orders), money(row.bookedValue), count(row.pending)]) tr.append(node('td', value));
        el('future-days').append(tr);
        if (row.orderList?.length) { const h = node('h3', row.today ? `Today · ${date(row.day)}` : date(row.day), 'day-heading'); h.dataset.day = row.day; tickets.push(h); }
        for (const order of row.orderList || []) tickets.push(ticket(order, row.day, open.has(order.id)));
      }
      el('future-order-list').replaceChildren(...tickets);
      if (window.placeEzCater) window.placeEzCater();
      if (focused) [...el('future-order-list').children].find((d) => d.dataset.orderId === focused)?.querySelector('summary')?.focus({preventScroll:true});
      el('future-details').hidden = !rows.length;
      el('future-empty').hidden = data.scanning || partial || tickets.length > 0 || !rows.length || Boolean(el('future-order-list').querySelector('.ez-ticket'));
      const stamps = rows.map((row) => new Date(row.freshAt).getTime()).filter(Number.isFinite);
      const oldest = stamps.length ? Math.min(...stamps) : NaN;
      const stale = rows.length && (!Number.isFinite(oldest) || Date.now() - oldest > 30 * 60000);
      const stamp = Number.isFinite(oldest) ? new Date(oldest).toLocaleString('en-US', { timeZone: 'America/New_York', month: 'short', day: 'numeric', hour: 'numeric', minute: '2-digit' }) : null;
      let notice = data.scanning ? 'Checking today and the next seven days… Orders appear as each day is checked.' : data.warning || (partial || valuePartial ? 'Some order details or amounts are incomplete. Missing values are shown as —.' : 'Open an order to see its items.');
      if (rows.some((row) => row.ordersOmitted > 0)) notice += ' Some orders exceed the list limit and are not shown.';
      if (stale) notice += ' Some snapshots may be out of date.';
      if (stamp) notice += ` Updated ${stamp}.`;
      el('future-notice').textContent = notice;
      el('future-notice').classList.toggle('warn', Boolean(data.warning || stale || (!data.scanning && (partial || valuePartial))));
    } catch {
      el('future-notice').textContent = 'Could not refresh orders. Any tickets shown are from the previous update. Trying again in a minute.';
      el('future-notice').classList.add('warn');
    } finally { timer = setTimeout(load, again); }
  }
  addEventListener('pagehide', () => clearTimeout(timer));
  load();
})();
