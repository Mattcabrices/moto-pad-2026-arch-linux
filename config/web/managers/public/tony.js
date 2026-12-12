const $ = (id) => document.getElementById(id);
function say(who, text, bad) {
  const d = document.createElement('div'); d.className = `msg ${who === 'You' ? 'me' : ''} ${bad ? 'warn' : ''}`;
  const b = document.createElement('b'); b.textContent = who; const p = document.createElement('p'); p.textContent = text;
  d.append(b, p); $('log').append(d); $('scroll').scrollTop = $('scroll').scrollHeight; return d;
}
async function ask(text) {
  if (!text.trim() || $('q').disabled) return;
  $('welcome').hidden = true; $('chips').hidden = true;
  $('send').disabled = true;
  for (const b of $('chips').children) b.disabled = true;
  say('You', text); $('q').value = ''; grow(); $('q').disabled = true;
  const wait = say('Tony', 'Thinking…');
  try {
    const r = await fetch('/api/tony', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ text }) });
    if (r.status === 401) { location.reload(); return; }
    let a = await r.json().catch(() => ({}));
    for (let i = 0; a.id ? i++ < 200 : false;) {
      await new Promise((f) => setTimeout(f, 2000));
      const p = await fetch(`/api/tony/${a.id}`);
      if (p.status === 401) { location.reload(); return; }
      const b = await p.json().catch(() => ({}));
      if (b.done || !p.ok) a = b;
    }
    wait.remove();
    if (a.answer) say('Tony', a.answer || ''); else say('Tony', a.error || 'Tony could not answer. Try again in a minute.', true);
  } catch { wait.remove(); say('Tony', 'No connection. Try again in a minute.', true); }
  $('q').disabled = false; $('send').disabled = false;
  for (const b of $('chips').children) b.disabled = false;
  $('q').focus();
}
function grow() { const q = $('q'); q.rows = Math.min(5, Math.max(1, q.value.split('\n').length, Math.ceil(q.value.length / 45))); }
$('q').addEventListener('input', grow);
$('form').addEventListener('submit', (e) => { e.preventDefault(); ask($('q').value); });
$('q').addEventListener('keydown', (e) => { if (e.key === 'Enter' && !e.shiftKey) { e.preventDefault(); $('form').requestSubmit(); } });
for (const b of $('chips').children) b.addEventListener('click', () => ask(b.textContent));
const topics = { sales: 'How are sales today?', week: 'What sold best last week?', menu: "What's on the menu?" };
const topic = new URLSearchParams(location.search).get('topic');
if (topics[topic]) { $('q').value = topics[topic]; $('q').focus(); }
