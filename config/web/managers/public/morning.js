// The morning view: today's estimate and weather, expected busy hours, yesterday, month pace and monthly totals.
// Everything is set with textContent; numbers come from the server's allowlist. No AI.
(() => {
  const el = (id) => document.getElementById(id);
  const node = (tag, text, cls) => { const n = document.createElement(tag); if (text !== undefined) n.textContent = text; if (cls) n.className = cls; return n; };
  const fin = (n) => typeof n === 'number' && Number.isFinite(n);
  const usd = (n) => (fin(n) ? n.toLocaleString('en-US', { style: 'currency', currency: 'USD', maximumFractionDigits: 0 }) : '—');
  const short = (n) => (!fin(n) ? '—' : n >= 1000 ? `$${(n / 1000).toFixed(n >= 100000 ? 0 : 1)}k` : `$${Math.round(n)}`);
  const pct = (a, b) => (fin(a) && fin(b) && b > 0 ? Math.round((a / b - 1) * 100) : null);
  const signed = (p) => (p === null ? '' : `${p > 0 ? '+' : p < 0 ? '−' : '±'}${Math.abs(p)}%`);
  const hourLabel = (h) => `${h % 12 || 12}${h < 12 ? 'a' : 'p'}`;
  const hourLong = (h) => `${h % 12 || 12} ${h < 12 ? 'AM' : 'PM'}`;
  const dayName = (s, opts) => new Date(`${s}T12:00:00Z`).toLocaleDateString('en-US', { timeZone: 'UTC', ...opts });
  const monthName = (ym, long) => new Date(`${ym}-15T12:00:00Z`).toLocaleDateString('en-US', { timeZone: 'UTC', month: long ? 'long' : 'short' });
  const todayKey = () => new Date().toLocaleDateString('en-CA', { timeZone: 'America/New_York' });

  function bars(container, rows, { label, value, title, emphasis, valueLabel }) {
    const max = Math.max(...rows.map(value).filter(fin), 0);
    container.replaceChildren();
    for (const r of rows) {
      const v = value(r), col = node('div', undefined, 'bar-col');
      col.title = title(r); col.tabIndex = 0; col.setAttribute('aria-label', title(r));
      const track = node('div', undefined, 'bar-track');
      const bar = node('div', undefined, `bar${emphasis && emphasis(r) ? ' strong' : ''}${r.partial ? ' partial' : ''}`);
      bar.style.height = `${max > 0 && fin(v) ? Math.max(2, (v / max) * 100) : 0}%`;
      if (valueLabel && valueLabel(r)) track.append(node('span', valueLabel(r), 'bar-value'));
      track.append(bar);
      col.append(track, node('span', label(r), 'bar-label'));
      container.append(col);
    }
  }

  function forecast(s, today) {
    const f = s.forecastToday, m = s.morning || {};
    const ok = f && fin(f.mid) && f.businessDate === today;
    // Today's actual sales lead, in bold; the forecast sits under it.
    const t = s.toast, live = t && t.businessDate === today && fin(t.netSales);
    el('todaySales').textContent = live ? usd(t.netSales) : '—';
    const reached = live && ok && t.netSales > 0 ? ` · ${Math.round((t.netSales / f.mid) * 100)}% of forecast` : '';
    el('todaySalesSub').textContent = live ? `So far${fin(t.orders) && t.orders > 0 ? ` · ${t.orders.toLocaleString('en-US')} orders` : ''}${reached}` : 'Waiting for Toast';
    el('fcMid').textContent = ok ? `Forecast ≈ ${usd(f.mid)}` : 'No forecast for today yet';
    el('fcSub').textContent = ok ? (fin(f.low) && fin(f.high) ? `Likely ${usd(f.low)} – ${usd(f.high)}` : 'Range unknown') : '';
    let basis = '';
    if (ok) {
      basis = f.source === 'model' ? "Tony's forecast from recent Toast days" : f.basis || 'Recent same weekdays';
      if (f.weatherApplied) basis += ` · ${f.weatherReason}`;
    }
    el('fcBasis').textContent = basis;

    // Weather: shown every day; it only changes the estimate where Galla's own history shows a measured effect.
    const w = m.weather;
    if (w && fin(w.highF)) {
      el('wxLine').textContent = w.lowF === w.highF ? `${w.highF}°F` : `${w.lowF}–${w.highF}°F`;
      el('wxRain').textContent = w.maxRainPct === null ? 'Rain chance unknown'
        : w.maxRainPct < 20 ? 'Little chance of rain'
        : `Rain chance up to ${w.maxRainPct}%${w.rainPeakHour !== null ? `, highest around ${hourLong(w.rainPeakHour)}` : ''}`;
      el('wxEffect').textContent = ok && f.weatherApplied ? 'Forecast adjusted for heat.' : 'No sales adjustment needed: rain and cold haven’t moved Galla’s daily sales.';
      el('wxEffect').title = w.note || '';
    } else {
      el('wxLine').textContent = '—'; el('wxRain').textContent = 'Forecast not available yet (saved each morning at 4:30)'; el('wxEffect').textContent = '';
    }

    // Busy hours: the usual share of the day for each hour, times today's estimate.
    const shape = (m.hourlyShape || []).filter((h) => h.hour >= 10 && h.hour <= 22 && h.share > 0.002);
    el('hoursWrap').hidden = !(ok && shape.length >= 4);
    if (!el('hoursWrap').hidden) {
      el('hoursDay').textContent = dayName(today, { weekday: 'long' });
      const rain = new Map((w?.hours || []).map((h) => [h.hour, h.rainPct]));
      const peak = shape.reduce((a, b) => (b.share > a.share ? b : a));
      const nowHour = Number(new Date().toLocaleString('en-US', { timeZone: 'America/New_York', hour: 'numeric', hour12: false })) % 24;
      bars(el('hoursBars'), shape.map((h) => ({ ...h, dollars: h.share * f.mid, rain: rain.get(h.hour), partial: h.hour < nowHour })), {
        label: (r) => hourLabel(r.hour), value: (r) => r.dollars, emphasis: (r) => r === peak || r.share >= peak.share * 0.75,
        valueLabel: (r) => (r.share >= peak.share * 0.75 ? short(r.dollars) : ''),
        title: (r) => `${hourLong(r.hour)}: about ${usd(r.dollars)} (${Math.round(r.share * 100)}% of the day)${fin(r.rain) ? ` · rain ${r.rain}%` : ''}`,
      });
      const busy = shape.filter((h) => h.share >= peak.share * 0.75).map((h) => h.hour);
      el('hoursBars').setAttribute('aria-label', `Busiest from ${hourLong(Math.min(...busy))} to ${hourLong(Math.max(...busy) + 1)}, peaking around ${hourLong(peak.hour)}.`);
    }
  }

  function yesterday(m) {
    const y = m.yesterday;
    if (!y || !fin(y.netSales)) {
      el('yTitle').textContent = 'Yesterday'; el('yNet').textContent = '—';
      el('ySub').textContent = 'Not in yet (saved each morning at 4:30)'; el('yCompare').textContent = ''; return;
    }
    const wd = dayName(y.businessDate, { weekday: 'long' });
    el('yTitle').textContent = `Yesterday · ${dayName(y.businessDate, { weekday: 'short', month: 'short', day: 'numeric' })}`;
    el('yNet').textContent = usd(y.netSales);
    el('ySub').textContent = fin(y.orders) && y.orders > 0 ? `${y.orders.toLocaleString('en-US')} orders · ${usd(y.netSales / y.orders)} average` : 'Toast net sales';
    const parts = [];
    if (fin(y.usualNetSales)) parts.push(`${signed(pct(y.netSales, y.usualNetSales))} vs a usual ${wd} (${usd(y.usualNetSales)})`);
    parts.push(fin(y.lastWeekNetSales) ? `last ${wd}: ${usd(y.lastWeekNetSales)}` : `no sales recorded last ${wd}`);
    el('yCompare').textContent = parts.join(' · ');
  }

  function month(m) {
    const p = m.monthPace;
    el('monthPace').textContent = '';
    if (p && p.completedDays > 0 && fin(p.prior4wkNetSales) && !p.completedMissing.length && !p.prior4wkMissing.length) {
      const d = pct(p.completedNetSales, p.prior4wkNetSales);
      el('monthPace').textContent = `Through yesterday: ${signed(d)} vs the same weekdays 4 weeks earlier`;
    } else if (p && p.completedMissing.length) {
      el('monthPace').textContent = `${p.completedMissing.length} day(s) this month not confirmed yet`;
    }
    el('projTitle').textContent = p?.month ? `${monthName(p.month, true)} projection` : 'Month-end projection';
    el('monthProj').textContent = p && fin(p.projectedNetSales) ? `≈ ${usd(p.projectedNetSales)}` : '—';
    const last = p && p.lastMonth && fin(p.lastMonthNetSales) ? `${monthName(p.lastMonth, true)}: ${usd(p.lastMonthNetSales)}${p.lastMonthComplete ? '' : ' (a day not confirmed)'}` : '';
    el('monthProjSub').textContent = p && fin(p.projectedNetSales)
      ? `Estimate: actual so far + a usual day for each day left${last ? ` · ${last}` : ''}` : `Not enough confirmed days yet${last ? ` · ${last}` : ''}`;

    const months = (m.months || []).filter((x) => fin(x.netSales));
    el('monthsWrap').hidden = months.length < 2;
    if (!el('monthsWrap').hidden) {
      const rows = months.map((x) => ({ ...x, partial: !x.complete }));
      bars(el('monthBars'), rows, {
        label: (r) => monthName(r.month), value: (r) => r.netSales, valueLabel: (r) => short(r.netSales),
        emphasis: (r) => r.complete,
        title: (r) => `${monthName(r.month, true)}: ${usd(r.netSales)}${r.closedDays ? ` · closed ${r.closedDays} day${r.closedDays === 1 ? '' : 's'}` : ''}${r.complete ? '' : r.missingDays ? ` · ${r.missingDays} day(s) not confirmed` : ` · ${r.days} days so far`}`,
      });
      el('monthBars').setAttribute('aria-label', rows.map((r) => `${monthName(r.month, true)} ${usd(r.netSales)}${r.complete ? '' : ' (partial)'}`).join('; '));
      el('monthsNote').textContent = 'The lighter bar is the month so far.';
    }
  }

  window.renderMorning = (s, today) => {
    try { forecast(s || {}, today || todayKey()); yesterday((s && s.morning) || {}); month((s && s.morning) || {}); } catch (e) { console.error(e); }
  };

  // Today's booked orders and ezCater orders come from the order scripts' own refreshes.
  document.addEventListener('bookings-loaded', (e) => {
    const row = (e.detail?.days || []).find((d) => d.today);
    if (!row) { el('todayBooked').textContent = '—'; el('todayBookedSub').textContent = e.detail?.scanning ? 'Checking bookings…' : 'Not available'; return; }
    const list = row.orderList || [], n = fin(row.orders) ? row.orders : row.observedOrders;
    el('todayBooked').textContent = fin(n) ? `${n} order${n === 1 ? '' : 's'}${fin(row.bookedValue) && n ? ` · ${usd(row.bookedValue)}` : ''}` : '—';
    const next = list.map((o) => new Date(o.scheduledAt)).filter((d) => Number.isFinite(d.getTime()) && d > new Date()).sort((a, b) => a - b)[0];
    el('todayBookedSub').textContent = next ? `Next ready at ${next.toLocaleTimeString('en-US', { timeZone: 'America/New_York', hour: 'numeric', minute: '2-digit' })}`
      : n ? 'All of today’s booked orders are past their time' : 'Nothing booked ahead for today';
  });
  document.addEventListener('ezcater-loaded', (e) => {
    const d = e.detail || {};
    if (!d.enabled) { el('todayEz').textContent = 'ezCater: not connected yet'; return; }
    const today = todayKey();
    const live = (d.orders || []).filter((o) => !['cancelled', 'rejected'].includes(o.lastEvent));
    const mine = live.filter((o) => o.eventAt && new Date(o.eventAt).toLocaleDateString('en-CA', { timeZone: 'America/New_York' }) === today);
    el('todayEz').textContent = mine.length ? `ezCater today: ${mine.length} order${mine.length === 1 ? '' : 's'}` : 'ezCater: none today';
  });
})();
