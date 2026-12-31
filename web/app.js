// Waveglass Station dashboard. Plain JavaScript, no build step.
'use strict';

const $ = (s, el = document) => el.querySelector(s);
const $$ = (s, el = document) => [...el.querySelectorAll(s)];
const esc = s => String(s ?? '').replace(/[&<>"']/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

const BAND_COLOR = {
  fm: '#9E73FA', air: '#4FB3FA', marine: '#33CCDB', pmr: '#FA9E4D', vhfbiz: '#F57591', uhfbiz: '#F57591',
  ham2m: '#6BDB7A', ham70: '#6BDB7A', hamhf: '#6BDB7A', sw: '#EDCC5C',
};
const ICONS = {
  fm: '<path d="M4 9h16v10H4z M8 9l8-5" fill="none" stroke="currentColor" stroke-width="2" stroke-linejoin="round"/><circle cx="9" cy="14" r="2" fill="currentColor"/>',
  air: '<path d="M12 3c.8 0 1.3.9 1.3 2v5l7 4v2l-7-2v4l2 1.5V21l-3.3-1-3.3 1v-1.5l2-1.5v-4l-7 2v-2l7-4V5c0-1.1.5-2 1.3-2z" fill="currentColor"/>',
  marine: '<path d="M4 15l2 4h12l2-4H4zM7 15V9h10v6M12 9V4" fill="none" stroke="currentColor" stroke-width="2" stroke-linejoin="round"/>',
  pmr: '<rect x="8" y="7" width="8" height="14" rx="2" fill="none" stroke="currentColor" stroke-width="2"/><path d="M10 7V3" stroke="currentColor" stroke-width="2"/><circle cx="12" cy="15" r="1.5" fill="currentColor"/>',
  biz: '<circle cx="8" cy="9" r="3" fill="currentColor"/><circle cx="16" cy="9" r="3" fill="currentColor"/><path d="M3 20c0-3 2-5 5-5s5 2 5 5M11 20c0-3 2-5 5-5s5 2 5 5" fill="none" stroke="currentColor" stroke-width="2"/>',
  ham: '<path d="M12 21V11M8 21l4-10 4 10M5 8a9 9 0 0 1 14 0M8 10.5a5 5 0 0 1 8 0" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round"/>',
  sw: '<circle cx="12" cy="12" r="8" fill="none" stroke="currentColor" stroke-width="2"/><path d="M4 12h16M12 4c3 3 3 13 0 16M12 4c-3 3-3 13 0 16" fill="none" stroke="currentColor" stroke-width="1.6"/>',
};
const iconKey = b => ({ vhfbiz: 'biz', uhfbiz: 'biz', ham2m: 'ham', ham70: 'ham', hamhf: 'ham' }[b] || b);
const color = b => BAND_COLOR[b] || '#9aa';
function icon(band) {
  const c = color(band);
  return `<span class="icon" style="background:${c}22;color:${c}"><svg viewBox="0 0 24 24">${ICONS[iconKey(band)] || ICONS.ham}</svg></span>`;
}

// ---- formatting ----
const mhz = (f, d) => (f / 1e6).toFixed(d ?? (f % 100000 === 0 ? 1 : f % 1000 === 0 ? 3 : 4)) + ' MHz';
function dur(s) {
  s = Math.max(0, Math.round(s));
  if (s < 60) return s + ' s';
  if (s < 3600) return Math.floor(s / 60) + ' min' + (s % 60 && s < 600 ? ' ' + (s % 60) + ' s' : '');
  if (s < 86400) { const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60); return h + ' h' + (m ? ' ' + m + ' min' : ''); }
  const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600); return d + ' day' + (d > 1 ? 's' : '') + (h ? ' ' + h + ' h' : '');
}
function ago(t) {
  const s = Date.now() / 1000 - t;
  if (s < 10) return 'just now';
  if (s < 60) return Math.round(s) + ' s ago';
  if (s < 3600) return Math.round(s / 60) + ' min ago';
  if (s < 86400) return Math.round(s / 3600) + ' h ago';
  return Math.round(s / 86400) + ' days ago';
}
function until(t) {
  const s = t - Date.now() / 1000;
  if (s < 3600) return 'within the hour';
  if (s < 86400) return 'in about ' + Math.round(s / 3600) + ' h';
  return 'in ' + Math.round(s / 86400) + ' days';
}
function clock(t) {
  const d = new Date(t * 1000), now = new Date();
  const hm = d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
  if (d.toDateString() === now.toDateString()) return hm;
  const y = new Date(now); y.setDate(now.getDate() - 1);
  if (d.toDateString() === y.toDateString()) return 'Yesterday ' + hm;
  return d.toLocaleDateString([], { weekday: 'short', day: 'numeric', month: 'short' }) + ' ' + hm;
}
const n0 = v => Number(v || 0).toLocaleString();
const DAYS = ['Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat', 'Sun'];
const DAYS_LONG = ['Mondays', 'Tuesdays', 'Wednesdays', 'Thursdays', 'Fridays', 'Saturdays', 'Sundays'];
const hourName = h => { const a = h % 12 || 12; return a + (h < 12 ? ' am' : ' pm'); };
function weekHourNow() { const d = new Date(); return ((d.getDay() + 6) % 7) * 24 + d.getHours(); }
function toast(msg) {
  const t = $('#toast'); t.textContent = msg; t.hidden = false;
  clearTimeout(toast.t); toast.t = setTimeout(() => t.hidden = true, 2600);
}

// ---- data ----
let live = null, hist = null, settings = null;
let feedBand = '*', heatBand = '*';
let tab = (location.hash || '#now').slice(1);

async function get(url) {
  const r = await fetch(url, { cache: 'no-store' });
  if (!r.ok) throw new Error(r.status);
  return r.json();
}
async function post(url, body) {
  const r = await fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
  const j = await r.json().catch(() => ({}));
  if (!r.ok) throw new Error(j.error || 'Something went wrong.');
  return j;
}

// ---- tabs ----
function showTab(t) {
  t = String(t).split('&')[0];
  if (!$('#tab-' + t)) t = 'now';
  tab = t;
  $$('.tabs button').forEach(b => b.classList.toggle('on', b.dataset.tab === t));
  $$('.tab').forEach(s => s.classList.toggle('on', s.id === 'tab-' + t));
  if (location.hash.split('&')[0] !== '#' + t) history.replaceState(null, '', '#' + t);
  render();
  if (t === 'aircraft') setTimeout(() => airMap && airMap.invalidateSize(), 50);
  if (t === 'ships') setTimeout(() => shipMap && shipMap.invalidateSize(), 50);
}
$('#tabs').addEventListener('click', e => { const b = e.target.closest('button'); if (b) showTab(b.dataset.tab); });
document.addEventListener('click', e => { const g = e.target.closest('[data-goto]'); if (g) showTab(g.dataset.goto); });

// ---- status ----
const STATE = {
  'starting': ['Starting', 'warn'],
  'no-receiver': ['No receiver', 'warn'],
  'scanning': ['Listening', 'live'],
  'fm-names': ['Reading FM names', 'live'],
  'aircraft': ['Watching aircraft', 'live'],
  'ships': ['Watching ships', 'live'],
  'recording': ['Recording', 'rec'],
  'error': ['Problem', 'err'],
  'remote': ['Listening for the Mac app', 'live'],
};
let APP = 'Waveglass Station';
function renderStatus() {
  const dot = $('#state-dot');
  if (!live) { dot.className = 'dot err'; $('#state-text').textContent = 'Station not reachable'; $('#foot-dot').className = 'dot err'; return; }
  const [txt, cls] = STATE[live.activity] || ['…', ''];
  dot.className = 'dot ' + cls; $('#foot-dot').className = 'dot ' + cls;
  $('#state-text').textContent = txt + (live.place ? ' · ' + live.place : '');
  renderNav();
  if (live.app && live.app !== APP) { APP = live.app; $$('#app-name, .app-name').forEach(e => e.textContent = APP); }
  const nLive = live.onAir.filter(s => s.live).length;
  document.title = (nLive ? `(${nLive}) ` : '') + APP;
  if (!live.setupDone && settings && !setupShown) showSetup();

  const titles = {
    'scanning': 'Listening',
    'fm-names': 'Reading FM station names',
    'aircraft': 'Listening for aircraft',
    'ships': 'Listening for ships',
    'recording': 'Recording a transmission',
    'no-receiver': 'Waiting for the receiver',
    'starting': 'Starting up',
    'error': 'Something is wrong',
    'remote': 'Lent to the Mac app',
  };
  $('#hero-title').textContent = titles[live.activity] || '';
  let detail = live.detail;
  if (live.activity === 'scanning')
    detail = `Sweeping ${live.hopsPerSweep} slices of spectrum, ${live.sweepSeconds ? live.sweepSeconds.toFixed(1) + ' s' : 'a few seconds'} per sweep. Now at ${mhz(live.hop, 1)}.`;
  if (live.activity === 'recording' && live.recording)
    detail = `Someone is talking on ${mhz(live.recording.freq)}. Scanning carries on when they stop.`;
  if (live.activity === 'remote' && live.remote) {
    const who = live.remote.listeners.length ? live.remote.listeners.join(' and ') : 'The Mac app';
    detail = `${who} ${live.remote.listeners.length > 1 ? 'are' : 'is'} listening through this radio. ${live.detail.replace(/^Listening for .*? on /, 'Tuned to ')}. Scanning resumes when ${live.remote.listeners.length > 1 ? 'they stop' : 'it stops'}.`;
  }
  $('#remote-resume').hidden = live.activity !== 'remote';
  $('#hero-detail').textContent = detail;
  $('#h-sweep').textContent = live.sweepSeconds ? live.sweepSeconds.toFixed(1) : '–';
  $('#h-scanned').textContent = live.scannedTotal ? dur(live.scannedTotal) : '–';
  $('#h-up').textContent = dur(live.now - live.started);
  $('#foot').textContent = `${live.receiverName || 'No receiver'} · gain ${live.gain} dB · input ${live.level} dBFS · ${n0(live.sweepsTotal)} sweeps · ${APP} ${live.version}` +
    (live.samplesLost ? ` · ${n0(live.samplesLost)} samples lost` : '');
}

function renderNav() {
  const set = (id, t) => { const e = $('#nav-' + id); if (e && e.textContent !== t) e.textContent = t; };
  const nLive = live ? live.onAir.filter(x => x.live).length : 0;
  set('now', !live ? '' : live.activity === 'recording' ? 'Recording a call' : nLive ? `${nLive} on air now` : (STATE[live.activity] || [''])[0]);
  if (hist) {
    const t = hist.totals;
    set('activity', `${n0(t.transmissions)} calls logged`);
    set('busy', `${n0(t.channels)} channels`);
    set('transmitters', `${n0(t.regulars)} regulars`);
    set('fm', t.stations ? `${t.named} of ${t.stations} named` : 'None yet');
    set('aircraft', `${n0(t.aircraft)} heard`);
    set('ships', `${n0((hist.ships || []).length)} heard`);
  }
  set('recordings', clips ? `${n0(clips.count)} kept` : '');
  if (settings) set('settings', settings.share ? (settings.grid ? 'On Atlas · ' + settings.grid.slice(0, settings.gridPrecise ? 8 : 6) : 'Atlas needs a location') : 'Atlas off');
}

function renderTiles() {
  if (!hist) return;
  const t = hist.totals;
  const tiles = [
    [n0(t.channels), 'channels found', 'busy'],
    [n0(t.transmissions), 'calls logged', 'activity'],
    [n0(t.regulars), 'regular transmitters', 'transmitters'],
    [`${t.named}<small style="font-size:14px;color:var(--faint)"> / ${t.stations}</small>`, 'FM stations named', 'fm'],
    [n0(t.aircraft), 'aircraft heard', 'aircraft'],
  ];
  $('#tiles').innerHTML = tiles.map(([v, l, g]) => `<button class="tile" data-goto="${g}"><span class="num">${v}</span><span class="lbl">${l}</span></button>`).join('');
}

function renderOnAir() {
  const el = $('#onair');
  if (!live) return;
  if (!live.receiver) { el.innerHTML = `<div class="empty"><b>The receiver isn't connected</b>Plug it in and listening starts by itself.</div>`; return; }
  if (live.activity === 'aircraft') { el.innerHTML = `<div class="empty"><b>Scanning resumes in a moment</b>The receiver is on 1090 MHz listening for aircraft.</div>`; return; }
  if (live.activity === 'ships') { el.innerHTML = `<div class="empty"><b>Scanning resumes in a moment</b>The receiver is on 162 MHz listening for ships.</div>`; return; }
  const list = live.onAir.slice().sort((a, b) => (b.live - a.live) || (b.last - a.last));
  if (!list.length) {
    el.innerHTML = `<div class="empty"><b>Quiet right now</b>Anything that comes on air shows up here within a second or two, and stays for a minute.</div>`;
    return;
  }
  el.innerHTML = list.map(s => `
    <div class="row">${icon(s.band)}
      <div class="main"><div class="t1">${s.live ? '<span class="live-dot"></span>' : ''}<span class="freq">${mhz(s.freq)}</span> · ${esc(s.bandName)}</div>
      <div class="t2">${s.digital ? 'Digital voice or data (can’t be listened to)' : esc(s.mode)} · ${s.count > 1 ? `heard ${n0(s.count)} times` : 'new channel'}${s.digital ? '' : ' · ' + esc(s.reason)}</div></div>
      <div class="side">${s.live ? 'on air ' + dur(live.now - s.since) : ago(s.last)}<br>${s.snr} dB</div>
      ${s.count ? starBtn(s.freq) : ''}
    </div>`).join('');
}

function feedRows(items, limit) {
  return items.slice(0, limit).map(x => `
    <div class="row">${icon(x.band)}
      <div class="main"><div class="t1"><span class="freq">${mhz(x.freq)}</span> · ${esc(x.bandName)}</div>
      <div class="t2">${esc(x.mode)} · on air ${x.end - x.start < 1 ? 'briefly' : 'for ' + dur(x.end - x.start)}${x.count > 1 ? ` · ${n0(x.count)} calls on this channel` : ''}</div></div>
      <div class="side">${clock(x.start)}<br>${ago(x.end)}</div>
    </div>`).join('');
}

function renderLatest() {
  if (!hist) return;
  $('#latest').innerHTML = hist.feed.length ? feedRows(hist.feed, 6)
    : `<div class="empty"><b>Nothing logged yet</b>Transmissions appear here as the scanner hears them. Busy channels can take a few minutes; quiet ones, hours.</div>`;
}

// ---- starred channels ----
const starred = f => !!(hist && hist.channels.find(c => c.freq === f && c.starred));
const starBtn = f => `<button class="star ${starred(f) ? 'on' : ''}" data-star="${f}" title="${starred(f) ? 'Starred: alerts and recordings are on' : 'Star: get alerts and recordings for this channel'}" aria-label="Star">${starred(f) ? '★' : '☆'}</button>`;
document.addEventListener('click', async e => {
  const b = e.target.closest('[data-star]');
  if (!b) return;
  const f = +b.dataset.star, on = !starred(f);
  try {
    await post('/api/channel', { freq: f, starred: on });
    const c = hist.channels.find(c => c.freq === f); if (c) c.starred = on;
    toast(on ? `Starred ${mhz(f)}` + (settings && settings.record === 0 ? '. Turn on recording in Settings to record it.' : '') : `${mhz(f)} unstarred`);
    render();
  } catch (err) { toast(err.message); }
});

// ---- recordings ----
let clips = null, clipsQ = '', clipsBand = '*', clipsTimer = null, clipsAsk = 0;
async function loadClips(changed) {   // changed: the search or the filter is new, so redraw even while a clip plays
  const ask = ++clipsAsk, args = [];
  if (clipsQ) args.push('q=' + encodeURIComponent(clipsQ));
  if (clipsBand !== '*') args.push('band=' + encodeURIComponent(clipsBand));
  let got;
  try { got = await get('/api/clips' + (args.length ? '?' + args.join('&') : '')); } catch { return; }
  if (ask !== clipsAsk) { if (changed) loadClips(true); return; }   // a newer request is on its way
  clips = got;
  if (tab === 'recordings') renderClips(changed === true);
}
function renderClips(redraw) {
  if (!clips) { loadClips(); return; }
  const note = $('#rec-note');
  const t = clips.transcriber || '';
  const narrowed = clipsQ || clipsBand !== '*';
  $('#rec-hint').textContent = (narrowed ? `${n0(clips.matched)} found` : `${n0(clips.count)} kept`)
    + (clips.matched > clips.clips.length ? `, newest ${n0(clips.clips.length)} shown` : '');
  const kinds = Object.fromEntries(clips.bands.map(b => [b.id, b.count]));
  if (clipsBand !== '*') kinds[clipsBand] ??= 0;   // the one you picked stays, even when the search leaves none of it
  const filter = $('#rec-filter');
  filter.hidden = clipsBand === '*' && clips.bands.length < 2;
  chips(filter, clipsBand, Object.keys(kinds), b => { clipsBand = b; loadClips(true); }, kinds);
  if (clips.record === 0) { note.hidden = false; note.innerHTML = 'Recording is off. Turn it on in <a href="#settings" data-goto="settings">Settings</a>.'; }
  else if (/isn't installed/.test(t)) { note.hidden = false; note.innerHTML = 'Recordings are kept, but there are no transcripts yet: whisper.cpp isn\'t installed. Run <code>station/install.sh --with-transcripts</code> once to add it.'; }
  else note.hidden = true;
  const el = $('#clips');
  // keep a playing clip playing
  const playing = $$('#clips audio').find(a => !a.paused);
  if (playing && !redraw) return;
  if (!clips.clips.length) {
    el.innerHTML = !clipsQ && clipsBand !== '*' ? '<div class="empty"><b>No recordings of this type</b>Pick another type, or All bands.</div>' : clipsQ ? `<div class="empty"><b>Nothing matches “${esc(clipsQ)}”</b>Try a word, a frequency like 446.006, or a band name.</div>`
      : `<div class="empty"><b>No recordings yet</b>${clips.record === 1 ? 'Star a busy channel on the Busy times page, and the next time someone talks on it, it is recorded here.' : 'The next time someone talks, it is recorded here.'}</div>`;
    return;
  }
  el.innerHTML = clips.clips.map(c => {
    const text = c.state === 0 ? '<span class="faint">Writing down what was said…</span>'
      : c.state === 2 ? '<span class="faint">No transcript</span>'
      : c.text ? '“' + hl(c.text) + '”' : '<span class="faint">No speech heard</span>';
    return `<div class="row clip">${icon(c.band)}
      <div class="main"><div class="t1"><span class="freq">${mhz(c.freq)}</span> · ${esc(c.bandName)} <span class="faint">· ${clock(c.start)} · ${c.duration.toFixed(0)} s</span></div>
      <div class="t2 said">${text}${c.by && c.state !== 0 ? ` <span class="faint">· ${esc(c.by)}</span>` : ''}</div>
      ${(f => f ? `<div class="t2 flight">✈ ${esc(f.callsign)}${planeLine(f) ? ` · ${planeLine(f)}` : ''}</div>` : '')(callFor(c))}
      <audio controls preload="none" src="/clips/${encodeURI(c.file)}"></audio></div>
      <div class="side"><a class="link" href="/clips/${encodeURI(c.file)}" download>Save</a><br><button class="link" data-del="${esc(c.file)}">Delete</button></div>
    </div>`;
  }).join('');
}
function hl(t) {
  const e = esc(t);
  if (!clipsQ || /^[\d.]+$/.test(clipsQ)) return e;
  const q = esc(clipsQ).replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
  return e.replace(new RegExp(q, 'gi'), m => `<mark>${m}</mark>`);
}
$('#rec-q').addEventListener('input', e => { clipsQ = e.target.value.trim(); clearTimeout(clipsTimer); clipsTimer = setTimeout(() => loadClips(true), 250); });
$('#clips').addEventListener('click', async e => {
  const b = e.target.closest('[data-del]');
  if (!b || !confirm('Delete this recording?')) return;
  try { await post('/api/clip-delete', { file: b.dataset.del }); loadClips(); } catch (err) { toast(err.message); }
});

// ---- panoramas ----
function renderPanos() {
  if (!live) return;
  const host = $('#panos');
  const keys = live.panoramas.map(p => p.key).join();
  if (host.dataset.keys !== keys) {
    host.dataset.keys = keys;
    host.innerHTML = live.panoramas.map(p => `
      <div class="pano" data-key="${esc(p.key)}">
        <div class="pano-head"><b style="color:${color(p.band)}">${esc(p.name)}</b><span>${mhz(p.lo, 1)} – ${mhz(p.hi, 1)}</span></div>
        <canvas></canvas>
      </div>`).join('') || `<div class="empty">No bands chosen. Pick some under Settings.</div>`;
  }
  for (const p of live.panoramas) {
    const cv = host.querySelector(`.pano[data-key="${CSS.escape(p.key)}"] canvas`);
    if (cv) drawPano(cv, p);
  }
}

function drawPano(cv, p) {
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth, h = cv.clientHeight;
  if (!w) return;
  if (cv.width !== Math.round(w * dpr)) { cv.width = Math.round(w * dpr); cv.height = Math.round(h * dpr); }
  const g = cv.getContext('2d');
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);
  const lv = p.levels, n = lv.length;
  if (!n) return;
  const lo = p.floor - 6, hi = p.floor + 40;
  const y = v => h - Math.max(0, Math.min(1, (v - lo) / (hi - lo))) * (h - 4) - 1;
  const c = color(p.band);
  const grad = g.createLinearGradient(0, 0, 0, h);
  grad.addColorStop(0, c + 'aa'); grad.addColorStop(1, c + '08');
  g.beginPath(); g.moveTo(0, h);
  for (let i = 0; i < n; i++) {
    const v = lv[i] <= -139 ? lo : lv[i];
    g.lineTo((i + .5) / n * w, y(v));
  }
  g.lineTo(w, h); g.closePath(); g.fillStyle = grad; g.fill();
  g.beginPath();
  for (let i = 0; i < n; i++) { const v = lv[i] <= -139 ? lo : lv[i]; const x = (i + .5) / n * w; i ? g.lineTo(x, y(v)) : g.moveTo(x, y(v)); }
  g.strokeStyle = c; g.lineWidth = 1.2; g.stroke();
  // live channels on this band
  for (const s of live.onAir) {
    if (!s.live || s.freq < p.lo || s.freq > p.hi) continue;
    const x = (s.freq - p.lo) / (p.hi - p.lo) * w;
    g.fillStyle = '#fff'; g.beginPath(); g.arc(x, 5, 2.5, 0, 7); g.fill();
  }
  // the scanner's position
  if (live.activity === 'scanning' && live.hop > p.lo - 3e6 && live.hop < p.hi + 3e6) {
    const span = 7.2e6 * 0.78 / 2;
    const a = (live.hop - span - p.lo) / (p.hi - p.lo) * w, b = (live.hop + span - p.lo) / (p.hi - p.lo) * w;
    g.fillStyle = 'rgba(255,255,255,.06)'; g.fillRect(a, 0, b - a, h);
  }
}

// ---- activity ----
function chips(el, current, bands, onPick, counts) {
  const present = ['*', ...bands];
  el.innerHTML = present.map(b => {
    const name = b === '*' ? 'All bands' : (settings?.bands.find(x => x.id === b)?.name || b);
    return `<button class="chip ${b === current ? 'on' : ''}" data-b="${b}">${b !== '*' ? `<span style="color:${color(b)}">●</span> ` : ''}${esc(name)}${counts && b !== '*' ? ` ${n0(counts[b])}` : ''}</button>`;
  }).join('');
  el.onclick = e => { const c = e.target.closest('.chip'); if (c) onPick(c.dataset.b); };
}

function renderFeed() {
  if (!hist) return;
  const bands = [...new Set(hist.feed.map(x => x.band))];
  chips($('#feed-filter'), feedBand, bands, b => { feedBand = b; renderFeed(); });
  const items = hist.feed.filter(x => feedBand === '*' || x.band === feedBand);
  $('#feed').innerHTML = items.length ? feedRows(items, 200)
    : `<div class="empty"><b>Nothing logged yet</b>Leave the station running; the log fills as people talk.</div>`;
}

// ---- busy times ----
function renderBusy() {
  if (!hist) return;
  const bands = Object.keys(hist.heatmap).filter(b => b !== '*' && b !== 'fm');
  if (heatBand !== '*' && !hist.heatmap[heatBand]) heatBand = '*';
  chips($('#heat-filter'), heatBand, bands, b => { heatBand = b; renderBusy(); });
  const hm = hist.heatmap[heatBand];
  const el = $('#heatmap');
  if (!hm) { el.innerHTML = ''; $('#heat-summary').innerHTML = 'Nothing scanned yet.'; $('#heat-legend').innerHTML = ''; return; }
  const vals = hm.busy;
  const max = Math.max(0.05, ...vals.filter(v => v != null));
  const nowH = weekHourNow();
  let html = '<div></div>' + Array.from({ length: 24 }, (_, h) => `<div class="hd">${h}</div>`).join('');
  for (let d = 0; d < 7; d++) {
    html += `<div class="dl">${DAYS[d]}</div>`;
    for (let h = 0; h < 24; h++) {
      const i = d * 24 + h, v = vals[i];
      const tip = `${DAYS[d]} ${String(h).padStart(2, '0')}:00 – ` + (v == null ? 'not listened yet' : Math.round(v * 100) + '% of the time busy');
      const style = v == null ? '' : `background:rgba(46,212,191,${(0.08 + 0.92 * Math.sqrt(v / max)).toFixed(3)})`;
      html += `<div class="c ${v == null ? 'na' : ''} ${i === nowH ? 'now' : ''}" style="${style}" title="${tip}"></div>`;
    }
  }
  el.innerHTML = html;
  $('#heat-legend').innerHTML = `<span>quiet</span><span class="ramp"></span><span>busiest (${Math.round(max * 100)}% of the time)</span>
    <span style="margin-left:12px" class="na"></span><span>not listened to yet</span><span style="margin-left:12px">outlined: this hour</span>`;

  // plain-language summary
  const scanned = vals.filter(v => v != null).length;
  const top = vals.map((v, i) => [v, i]).filter(x => x[0] > 0).sort((a, b) => b[0] - a[0]).slice(0, 3);
  let s = `Listened to <b>${scanned} of the 168 hours</b> in a week so far (${dur(hm.observed)} in total). `;
  if (top.length) s += 'Busiest: ' + top.map(([v, i]) => `<b>${DAYS_LONG[Math.floor(i / 24)]} around ${hourName(i % 24)}</b> (${Math.round(v * 100)}%)`).join(', ') + '.';
  else s += 'No voice traffic heard yet.';
  if (scanned < 168) s += ' The picture fills in as the station runs through the week.';
  $('#heat-summary').innerHTML = s;

  // channels
  const chans = hist.channels.filter(c => heatBand === '*' || c.band === heatBand);
  $('#channels').innerHTML = chans.length ? chans.slice(0, 60).map(c => {
    const mx = Math.max(0.01, ...c.profile.filter(v => v != null));
    const bars = c.profile.map((v, h) => v == null ? `<i class="na" title="${hourName(h)}: not listened"></i>`
      : `<i style="height:${Math.max(4, v / mx * 100)}%" title="${hourName(h)}: ${Math.round(v * 1000) / 10}%"></i>`).join('');
    return `<div class="row">${icon(c.band)}
      <div class="main"><div class="t1"><span class="freq">${mhz(c.freq)}</span> · ${esc(c.bandName)}</div>
      <div class="t2">${c.digital ? 'Digital voice or data · ' : ''}${n0(c.count)} transmissions · ${dur(c.onAir)} on air · last ${ago(c.last)}${c.regulars ? ` · ${c.regulars} regular transmitter${c.regulars > 1 ? 's' : ''}` : ''}</div></div>
      <div class="spark" title="by hour of the day, midnight to midnight">${bars}</div>
      ${starBtn(c.freq)}
    </div>`;
  }).join('') : `<div class="empty"><b>No channels yet</b>Busy channels show up here after the scanner has heard them a few times.</div>`;
}

// ---- transmitters ----
const KIND = { fixed: ['Fixed station', 'teal', 'Arrives at the same strength every time: a base station or repeater.'],
               mobile: ['Mobile', 'amber', 'Strength changes from call to call: a handheld or vehicle radio.'],
               unknown: ['Not sure yet', '', 'Needs a few more calls to tell.'] };
function strengthWord(l) { return l >= 30 ? 'Very strong' : l >= 20 ? 'Strong' : l >= 12 ? 'Moderate' : 'Weak'; }

function renderXmtrs() {
  if (!hist) return;
  const by = new Map();
  for (const t of hist.transmitters) { if (!by.has(t.channel)) by.set(t.channel, []); by.get(t.channel).push(t); }
  const chans = [...by.entries()].sort((a, b) => b[1].reduce((s, t) => s + t.transmissions, 0) - a[1].reduce((s, t) => s + t.transmissions, 0));
  if (!chans.length) {
    $('#xmtrs').innerHTML = `<div class="card"><div class="empty"><b>No regulars yet</b>A transmitter shows up here once it has been heard three times. On a busy channel that takes minutes; on a quiet one, a day or two.</div></div>`;
    return;
  }
  $('#xmtrs').innerHTML = chans.slice(0, 40).map(([f, list]) => `
    <div class="card xch">
      <div class="card-head"><h2>${icon(list[0].band).replace('class="icon"', 'class="icon" style="display:inline-grid;vertical-align:middle;margin-right:8px;width:24px;height:24px"')}${mhz(f)} <span class="hint">· ${esc(list[0].bandName)}</span></h2>
      <span class="hint">${list.length} transmitter${list.length > 1 ? 's' : ''} told apart</span></div>
      <div class="xgrid">${list.sort((a, b) => a.tag.localeCompare(b.tag)).map(t => {
        const k = KIND[t.kind] || KIND.unknown;
        return `<div class="xcard">
          <div class="xhead"><div class="xtag" style="color:${color(t.band)}">${esc(t.tag)}</div>
            <div style="min-width:0"><div class="xname" data-id="${esc(t.id)}" title="Click to name it">${esc(t.name || 'Transmitter ' + t.tag)}</div>
            <span class="badge ${k[1]}" title="${esc(k[2])}">${k[0]}</span></div></div>
          <div class="xfacts">
            <div><span>Calls</span>${n0(t.transmissions)}</div>
            <div><span>On air</span>${dur(t.onAir)}</div>
            <div><span>Strength here</span>${strengthWord(t.level)} (${Math.round(t.level)} dB ± ${t.levelSD.toFixed(1)})</div>
            <div><span>Off frequency by</span>${t.offset > 0 ? '+' : ''}${Math.round(t.offset)} Hz</div>
            <div><span>Heard on</span>${t.days} day${t.days > 1 ? 's' : ''}</div>
            <div><span>Last heard</span>${ago(t.last)}</div>
          </div>
        </div>`; }).join('')}
      </div>
    </div>`).join('');
}
document.addEventListener('click', async e => {
  const n = e.target.closest('.xname');
  if (!n) return;
  const name = prompt('Name this transmitter (leave empty to clear):', n.textContent.startsWith('Transmitter ') ? '' : n.textContent);
  if (name === null) return;
  try { await post('/api/transmitter', { id: n.dataset.id, name }); toast('Saved'); loadHistory(); } catch (err) { toast(err.message); }
});

// ---- FM ----
function renderStations() {
  if (!hist) return;
  const list = hist.stations.slice().sort((a, b) => a.freq - b.freq);
  if (!list.length) {
    $('#stations').innerHTML = `<div class="card" style="grid-column:1/-1"><div class="empty"><b>No FM stations yet</b>${settings && !settings.bands.find(b => b.id === 'fm')?.enabled ? 'FM Radio is switched off under Settings.' : 'They appear after the first sweep of the FM band.'}</div></div>`;
    return;
  }
  $('#stations').innerHTML = list.map(s => {
    const bars = [6, 12, 20, 28].map((th, i) => `<i class="${s.snr >= th ? 'on' : ''}" style="height:${(i + 1) * 25}%"></i>`).join('');
    const nm = s.name ? `<div class="sname">${esc(s.name)}</div>`
      : `<div class="sname unknown">${s.tries ? (s.tries >= 3 ? 'Sends no name' : 'Name not read yet') : 'Reading name soon'}</div>`;
    return `<div class="station">
      <div style="display:flex;justify-content:space-between;align-items:center"><span class="sfreq freq">${mhz(s.freq, 1)}</span><span class="bars" title="signal ${s.snr} dB">${bars}</span></div>
      ${nm}
      <div class="stext">${esc(s.text) || (s.type ? '' : '&nbsp;')}${s.type ? `<div style="margin-top:4px"><span class="badge blue">${esc(s.type)}</span></div>` : ''}</div>
      <div class="hint" style="margin-top:6px">last heard ${ago(s.last)}</div>
    </div>`;
  }).join('');
}

// ---- aircraft details ----
// adsbdb.com (free, no key) turns an aircraft's ICAO address into its registration, type and
// operator, and a callsign into its route and the airline's spoken callsign. Your browser asks it
// directly, nothing goes through the station, and answers are kept in this browser for 30 days.
const DB_KEY = 'waveglass.adsbdb', DB_DAYS = 30;
let adsbdb = {}; try { adsbdb = JSON.parse(localStorage.getItem(DB_KEY) || '{}'); } catch {}
const dbPending = new Set();
function dbSave() { try { localStorage.setItem(DB_KEY, JSON.stringify(adsbdb)); } catch {} }
function dbFresh(k) { const e = adsbdb[k]; return e && Date.now() - e.at < DB_DAYS * 864e5; }
async function dbGet(k, url, pick) {
  if (dbFresh(k) || dbPending.has(k) || dbPending.size > 4) return;
  dbPending.add(k);
  try {
    const r = await fetch(url);
    const j = r.ok ? await r.json() : null;
    adsbdb[k] = { at: Date.now(), v: j ? pick(j.response) : null };
    dbSave();
    render();
  } catch { /* offline: try again later */ } finally { dbPending.delete(k); }
}
function planeInfo(p) {
  const k = 'a:' + p.icao + ':' + (p.callsign || '');
  dbGet(k, `https://api.adsbdb.com/v0/aircraft/${p.icao}` + (p.callsign ? `?callsign=${encodeURIComponent(p.callsign)}` : ''), r => {
    const a = r.aircraft || {}, f = r.flightroute || null, place = x => x ? (x.municipality || x.name) : null;
    return { reg: a.registration, type: [a.manufacturer, a.type].filter(Boolean).join(' '), owner: a.registered_owner, thumb: a.url_photo_thumbnail,
             from: f && place(f.origin), to: f && place(f.destination), airline: f?.airline?.name, said: f?.airline?.callsign };
  });
  return adsbdb[k]?.v || null;
}
// how an airline's flights say their callsign on the radio: SAA301 is "Springbok 301"
function spoken(icao3) {
  const k = 'l:' + icao3;
  dbGet(k, `https://api.adsbdb.com/v0/airline/${icao3}`, r => (Array.isArray(r) && r[0]?.callsign) || null);
  return adsbdb[k]?.v || null;
}
function planeLine(p) {
  const i = planeInfo(p); if (!i) return '';
  const parts = [i.reg, i.type, i.airline || (i.owner && i.owner !== 'Private' ? i.owner : null)].filter(Boolean).map(esc);
  if (i.from && i.to) parts.push(`${esc(i.from)} → ${esc(i.to)}`);
  return parts.join(' · ');
}

// which aircraft a call on the airband was: the transcript names a flight the station saw around then
const WORDS = { zero: 0, oh: 0, one: 1, two: 2, three: 3, tree: 3, four: 4, five: 5, fife: 5, six: 6, seven: 7, eight: 8, nine: 9, niner: 9 };
const NATO = { A: 'alpha', B: 'bravo', C: 'charlie', D: 'delta', E: 'echo', F: 'foxtrot', G: 'golf', H: 'hotel', I: 'india', J: 'juliett', K: 'kilo', L: 'lima', M: 'mike',
               N: 'november', O: 'oscar', P: 'papa', Q: 'quebec', R: 'romeo', S: 'sierra', T: 'tango', U: 'uniform', V: 'victor', W: 'whiskey', X: 'x-ray', Y: 'yankee', Z: 'zulu' };
function said(text) {
  // "Springbok three zero one" and "Springbok 3-0-1" both become "springbok 301"
  return ' ' + text.toLowerCase().replace(/juliet\b/g, 'juliett').replace(/whisky\b/g, 'whiskey').replace(/[^a-z0-9 -]/g, ' ')
    .replace(/\b(zero|oh|one|two|three|tree|four|five|fife|six|seven|eight|nine|niner)\b/g, w => WORDS[w])
    .replace(/(\d)[\s-]+(?=\d)/g, '$1').replace(/\s+/g, ' ') + ' ';
}
function callFor(clip) {
  if (clip.band !== 'air' || !clip.text || !hist) return null;
  const t = said(clip.text);
  for (const p of hist.planes) {
    if (!p.callsign || clip.start < p.first - 900 || clip.start > p.last + 900) continue;
    const m = /^([A-Z]{3})(\d[0-9A-Z]*)$/.exec(p.callsign);
    let forms = [];
    if (m) { const w = spoken(m[1]); if (w) forms.push(`${w.toLowerCase()} ${m[2].toLowerCase()}`); forms.push(`${m[1].toLowerCase()} ${m[2].toLowerCase()}`); }
    // light aircraft use their registration, often only the last three letters: ZS-ABC is "Alpha Bravo Charlie"
    else if (/^[A-Z0-9]{4,6}$/.test(p.callsign) && /^[A-Z]+$/.test(p.callsign.slice(-3))) {
      const nato = [...p.callsign].map(ch => NATO[ch] || ch.toLowerCase());
      forms.push(nato.join(' '), nato.slice(-3).join(' '));
    }
    if (forms.some(f => t.includes(' ' + f + ' '))) return p;
  }
  return null;
}

// ---- aircraft ----
let airMap = null, airLayer = null, leafletLoading = false;
function loadLeaflet(cb) {
  if (window.L) return cb();
  if (leafletLoading) return;
  leafletLoading = true;
  const css = document.createElement('link');
  css.rel = 'stylesheet'; css.href = 'https://unpkg.com/leaflet@1.9.4/dist/leaflet.css';
  document.head.appendChild(css);
  const s = document.createElement('script');
  s.src = 'https://unpkg.com/leaflet@1.9.4/dist/leaflet.js';
  s.onload = cb;
  s.onerror = () => { $('#air-map-card').hidden = true; };
  document.head.appendChild(s);
}

function renderAircraft() {
  if (!live) return;
  const a = live.aircraft;
  const now = live.now;
  let hint;
  if (!a.minutes) hint = 'Aircraft listening is off (Settings).';
  else if (a.active) hint = `Listening now, ${Math.max(0, Math.round(a.sessionEnd - now))} s left`;
  else hint = `Listens ${a.minutes} minute${a.minutes > 1 ? 's' : ''} in every 10 · next in ${dur(Math.max(0, a.next - now))}`;
  $('#air-hint').textContent = hint;
  const list = a.list.slice().sort((x, y) => y.last - x.last);
  if (!list.length) {
    $('#air-now').innerHTML = `<div class="empty"><b>No aircraft in the last 20 minutes</b>Airliners broadcast their position on 1090 MHz. The small antenna hears them best near a window with a clear view of the sky, ideally outdoors and up high. ${n0(a.messages)} messages decoded since the station started.</div>`;
  } else {
    $('#air-now').innerHTML = `<div class="tablewrap"><table class="t"><thead><tr><th>Flight</th><th>Altitude</th><th>Speed</th><th>Heading</th><th>Climb</th><th>Heard</th></tr></thead><tbody>` +
      list.map(p => `<tr><td><b>${esc(p.callsign || p.icao)}</b>${p.callsign ? ` <span class="hint">${p.icao}</span>` : ''}${planeLine(p) ? `<br><span class="hint">${planeLine(p)}</span>` : ''}</td>
        <td>${p.altitude != null ? n0(p.altitude) + ' ft' : '–'}</td><td>${p.speed != null ? p.speed + ' kn' : '–'}</td>
        <td>${p.track != null ? p.track + '°' : '–'}</td>
        <td>${p.vrate != null ? (p.vrate > 0 ? '↑ ' : p.vrate < 0 ? '↓ ' : '') + n0(Math.abs(p.vrate)) + ' ft/min' : '–'}</td>
        <td>${ago(p.last)}</td></tr>`).join('') + `</tbody></table></div>`;
  }
  const pos = list.filter(p => p.lat != null);
  $('#air-map-card').hidden = !pos.length;
  if (pos.length && tab === 'aircraft') loadLeaflet(() => {
    if (!airMap) {
      airMap = L.map('air-map', { attributionControl: true, zoomControl: true });
      L.tileLayer('https://{s}.basemaps.cartocdn.com/dark_all/{z}/{x}/{y}{r}.png', {
        attribution: '&copy; OpenStreetMap, &copy; CARTO', maxZoom: 12 }).addTo(airMap);
      airLayer = L.layerGroup().addTo(airMap);
      airMap.fitBounds(L.latLngBounds(pos.map(p => [p.lat, p.lon])).pad(0.5), { maxZoom: 9 });
    }
    airLayer.clearLayers();
    for (const p of pos) {
      if (p.trail && p.trail.length > 1) L.polyline(p.trail, { color: '#4FB3FA', weight: 2, opacity: .6 }).addTo(airLayer);
      L.circleMarker([p.lat, p.lon], { radius: 6, color: '#4FB3FA', fillColor: '#4FB3FA', fillOpacity: .9 })
        .bindTooltip(`${esc(p.callsign || p.icao)} · ${p.altitude != null ? n0(p.altitude) + ' ft' : ''}`, { permanent: true, direction: 'right', className: '' })
        .addTo(airLayer);
    }
  });
}

function renderPlanes() {
  if (!hist) return;
  const list = hist.planes.slice().sort((a, b) => b.last - a.last);
  $('#planes-hint').textContent = list.length ? `${n0(list.length)} different aircraft` : '';
  $('#planes').innerHTML = list.length ? list.slice(0, 200).map((p, i) => { const info = i < 60 ? planeLine(p) : ''; const th = i < 60 ? planeInfo(p)?.thumb : null; return `
    <div class="row">${th ? `<img class="plane-thumb" src="${esc(th)}" alt="" loading="lazy" referrerpolicy="no-referrer">` : icon('air')}
      <div class="main"><div class="t1"><b>${esc(p.callsign || p.icao)}</b> <span class="hint">${p.icao}</span></div>
      ${info ? `<div class="t2">${info}</div>` : ''}
      <div class="t2">${p.sightings > 1 ? `seen ${p.sightings} times` : 'seen once'} · ${n0(p.messages)} messages${p.maxAltitude ? ` · up to ${n0(p.maxAltitude)} ft` : ''}</div></div>
      <div class="side">${clock(p.last)}<br>${ago(p.last)}</div>
    </div>`; }).join('') : `<div class="empty">None yet.</div>`;
}

// ---- ships ----
// AIS ship types, by tens (ITU-R M.1371)
function shipKind(t) {
  if (t >= 60 && t < 70) return 'Passenger'; if (t >= 70 && t < 80) return 'Cargo'; if (t >= 80 && t < 90) return 'Tanker';
  if (t === 30) return 'Fishing'; if (t === 31 || t === 32 || t === 52) return 'Tug'; if (t === 36) return 'Sailing'; if (t === 37) return 'Pleasure craft';
  if (t === 50) return 'Pilot'; if (t === 51) return 'Search and rescue'; if (t === 35) return 'Military'; if (t === 55) return 'Law enforcement';
  if (t >= 40 && t < 50) return 'High-speed craft'; return '';
}
let shipMap = null, shipLayer = null;
function renderShips() {
  if (!live || !live.ships) return;
  const s = live.ships, now = live.now;
  $('#ship-hint').textContent = !s.minutes ? 'Ship listening is off (Settings).'
    : s.active ? `Listening now, ${Math.max(0, Math.round(s.sessionEnd - now))} s left`
    : `Listens ${s.minutes} minute${s.minutes > 1 ? 's' : ''} in every 10 · next in ${dur(Math.max(0, s.next - now))}`;
  const list = s.list.slice().sort((x, y) => y.last - x.last);
  $('#ship-now').innerHTML = !list.length
    ? `<div class="empty"><b>No ships in the last hour</b>Ships report their name and position on AIS, 161.975 and 162.025 MHz. Within sight of the sea, an antenna up high hears them 20 to 40 km out. ${n0(s.messages)} reports decoded since the station started.</div>`
    : `<div class="tablewrap"><table class="t"><thead><tr><th>Ship</th><th>Kind</th><th>Speed</th><th>Course</th><th>Going to</th><th>Heard</th></tr></thead><tbody>` +
      list.map(p => `<tr><td><b>${esc(p.name || p.mmsi)}</b>${p.name ? ` <span class="hint">${p.mmsi}</span>` : ''}</td><td>${esc(shipKind(p.type)) || '–'}</td>
        <td>${p.speed != null ? p.speed + ' kn' : '–'}</td><td>${p.course != null ? p.course + '°' : '–'}</td><td>${esc(p.destination) || '–'}</td><td>${ago(p.last)}</td></tr>`).join('') + `</tbody></table></div>`;
  const pos = list.filter(p => p.lat != null);
  $('#ship-map-card').hidden = !pos.length;
  if (pos.length && tab === 'ships') loadLeaflet(() => {
    if (!shipMap) {
      shipMap = L.map('ship-map', { attributionControl: true, zoomControl: true });
      L.tileLayer('https://{s}.basemaps.cartocdn.com/dark_all/{z}/{x}/{y}{r}.png', { attribution: '&copy; OpenStreetMap, &copy; CARTO', maxZoom: 14 }).addTo(shipMap);
      shipLayer = L.layerGroup().addTo(shipMap);
      shipMap.fitBounds(L.latLngBounds(pos.map(p => [p.lat, p.lon])).pad(0.5), { maxZoom: 11 });
    }
    shipLayer.clearLayers();
    for (const p of pos) L.circleMarker([p.lat, p.lon], { radius: 6, color: '#2E9BD6', fillColor: '#2E9BD6', fillOpacity: .9 })
      .bindTooltip(`${esc(p.name || p.mmsi)}${p.speed ? ` · ${p.speed} kn` : ''}`, { permanent: true, direction: 'right' }).addTo(shipLayer);
  });
}
function renderShipLog() {
  if (!hist) return;
  const list = (hist.ships || []).slice().sort((a, b) => b.last - a.last);
  $('#shiplog-hint').textContent = list.length ? `${n0(list.length)} different ships` : '';
  $('#shiplog').innerHTML = list.length ? list.slice(0, 200).map(p => `
    <div class="row">${icon('marine')}
      <div class="main"><div class="t1"><b>${esc(p.name || p.mmsi)}</b> <span class="hint">MMSI ${p.mmsi}</span></div>
      <div class="t2">${p.sightings > 1 ? `seen ${p.sightings} times` : 'seen once'} · ${n0(p.messages)} reports${p.position ? '' : ' · no position yet'}</div></div>
      <div class="side">${clock(p.last)}<br>${ago(p.last)}</div>
    </div>`).join('') : `<div class="empty">None yet.</div>`;
}

// ---- settings ----
function renderSettings() {
  if (!settings) return;
  $('#band-toggles').innerHTML = settings.bands.map(b => `
    <label class="item band-item" title="${esc(b.about)}">
      <div class="band-row">${icon(b.id)}<div class="lbl"><b>${esc(b.name)}</b><small>${esc(b.subtitle)} · ${mhz(b.lo, b.hi - b.lo < 2e6 ? 1 : 0).replace(' MHz', '')}–${mhz(b.hi, b.hi - b.lo < 2e6 ? 1 : 0)}</small></div></div>
      <div class="ctl"><input type="checkbox" class="switch" data-band="${b.id}" ${b.enabled ? 'checked' : ''}></div>
    </label>`).join('');
  $('#s-plan').value = String(settings.bandPlan || 0);
  $('#plan-now').textContent = ['', '2 m is 144–146 MHz and 70 cm is 430–440 MHz, as in ITU Region 1.',
    '2 m is 144–148 MHz and 70 cm is 430–450 MHz, as in ITU Region 2.', '2 m is 144–148 MHz and 70 cm is 430–450 MHz, as in ITU Region 3.'][settings.bandPlanInUse];
  $('#s-air').value = String(settings.aircraftMinutes);
  $('#s-ships').value = String(settings.shipsMinutes ?? 1);
  if (!$('#s-air').value) $('#s-air').value = '1';
  $('#s-fm').checked = settings.fmNames;
  $('#s-gain').value = settings.gain; $('#s-gain-v').textContent = settings.gain + ' dB';
  $('#s-thr').value = settings.threshold; $('#s-thr-v').textContent = settings.threshold + ' dB';
  $('#s-ppm').value = settings.ppm;
  if (document.activeElement !== $('#s-place')) $('#s-place').value = settings.place;
  if (document.activeElement !== $('#s-antenna')) $('#s-antenna').value = settings.antenna;
  if (document.activeElement !== $('#s-grid')) $('#s-grid').value = settings.grid;
  renderLocation();
  $('#s-rx').innerHTML = `<option value="auto">Automatic</option>` + settings.receivers.map(r =>
    `<option value="${r.id}">${esc(r.label)}${r.attached ? '' : ' (not plugged in)'}</option>`).join('');
  $('#s-rx').value = settings.receiver;
  $('#rx-now').textContent = settings.receiverName ? 'In use: ' + settings.receiverName + '. Automatic picks whichever is plugged in.' : 'None found. Automatic picks whichever is plugged in.';
  $('#s-light').checked = settings.light;
  $('#s-record').value = String(settings.record);
  $('#s-transcribe').checked = settings.transcribe;
  $('#s-clipsmb').value = String(settings.clipsMB);
  if (!$('#s-clipsmb').value) { $('#s-clipsmb').insertAdjacentHTML('beforeend', `<option value="${settings.clipsMB}">${settings.clipsMB} MB</option>`); $('#s-clipsmb').value = String(settings.clipsMB); }
  $('#whisper-state').textContent = settings.transcriber;
  $('#ts-state').textContent = settings.transcriberUrl
    ? 'Connected to ' + settings.transcriberUrl + '. ' + (settings.transcriberStatus || 'New recordings go there; this Station takes over if it is away for 30 minutes.')
    : 'A computer of yours running Waveglass Transcriber writes much better transcripts with a large model. Paste the connect code it prints when you add this Station.';
  $('#s-tscode').placeholder = settings.transcriberUrl ? 'saved (paste a new code to replace it)' : 'https://your-server:8458#…';
  $('#ts-remove').hidden = !settings.transcriberUrl;
  $('#s-tslang').value = settings.transcriberLanguage || 'en';
  if (document.activeElement !== $('#s-ntfy')) $('#s-ntfy').value = settings.ntfyUrl;
  $('#s-tgtoken').placeholder = settings.telegramToken ? 'saved (type to replace)' : '123456:ABC…';
  if (document.activeElement !== $('#s-tgchat')) $('#s-tgchat').value = settings.telegramChat;
  $('#s-al-star').checked = settings.alertStarred;
  $('#s-al-xmtr').checked = settings.alertNewTransmitter;
  $('#s-al-air').checked = settings.alertAircraft;
  $('#s-share').checked = settings.share;
  $('#share-state').textContent = !settings.share ? 'Off. Nothing is sent.'
    : !settings.grid ? 'Waiting for the location above. Nothing is sent until it is set.'
    : settings.grid.length == 4 ? 'The location above is only a rough square (about 185 × 111 km). Set it more exactly so the map can place the station to about 5 km.'
    : (settings.shareQueued ? `On. ${settings.shareQueued} summar${settings.shareQueued == 1 ? 'y is' : 'ies are'} waiting for the internet. ` : 'On. ')
      + (settings.shareStatus && settings.shareStatus != 'Sent' ? settings.shareStatus + ' ' : '')
      + (settings.shareLast ? 'Last sent ' + ago(settings.shareLast) + '. ' : '')
      + (!settings.shareQueued && settings.shareNext > Date.now() / 1000 ? 'The next summary is made ' + until(settings.shareNext) + '.' : '')
      + (settings.clockSynced ? '' : ' The clock has not been set from the internet yet, so the hours may be off; the summary says so.');
  $('#data-dir').textContent = `Everything is kept in ${settings.dataDir} on the station's computer, saved every ${settings.light ? '5 minutes' : 'minute'}.`;
}

async function saveSettings(partial, quiet) {
  try {
    await post('/api/settings', partial);
    settings = await get('/api/settings');
    renderSettings();
    if (!quiet) toast('Saved');
    return true;
  } catch (e) { toast(e.message); return false; }
}

$('#band-toggles').addEventListener('change', e => {
  const cb = e.target.closest('input[data-band]');
  if (!cb) return;
  const scan = $$('#band-toggles input[data-band]').filter(x => x.checked).map(x => x.dataset.band);
  if (!scan.length) { cb.checked = true; toast('Keep at least one band'); return; }
  saveSettings({ scan });
});
$('#s-plan').addEventListener('change', e => saveSettings({ bandPlan: +e.target.value }));
$('#s-air').addEventListener('change', e => saveSettings({ aircraftMinutes: +e.target.value }));
$('#s-ships').addEventListener('change', e => saveSettings({ shipsMinutes: +e.target.value }));
$('#s-fm').addEventListener('change', e => saveSettings({ fmNames: e.target.checked }));
$('#s-gain').addEventListener('input', e => $('#s-gain-v').textContent = e.target.value + ' dB');
$('#s-gain').addEventListener('change', e => saveSettings({ gain: +e.target.value }));
$('#s-thr').addEventListener('input', e => $('#s-thr-v').textContent = e.target.value + ' dB');
$('#s-thr').addEventListener('change', e => saveSettings({ threshold: +e.target.value }));
$('#s-ppm').addEventListener('change', e => saveSettings({ ppm: +e.target.value }));
$('#s-rx').addEventListener('change', e => saveSettings({ receiver: e.target.value }));
$('#s-light').addEventListener('change', e => saveSettings({ light: e.target.checked }));
$('#s-record').addEventListener('change', e => saveSettings({ record: +e.target.value }));
$('#s-transcribe').addEventListener('change', e => saveSettings({ transcribe: e.target.checked }));
$('#s-clipsmb').addEventListener('change', e => saveSettings({ clipsMB: +e.target.value }));
$('#s-tslang').addEventListener('change', e => saveSettings({ transcriberLanguage: e.target.value }));
async function testTranscriber() {
  $('#ts-msg').textContent = 'Asking the transcriber…';
  try { const r = await post('/api/transcriber-test', {}); $('#ts-msg').textContent = r.message; }
  catch (e) { $('#ts-msg').textContent = e.message; }
}
$('#ts-save').addEventListener('click', async () => {
  const code = $('#s-tscode').value.trim();
  if (!code) { $('#ts-msg').textContent = 'Paste the connect code first.'; return; }
  if (await saveSettings({ transcriberCode: code }, true)) { $('#s-tscode').value = ''; testTranscriber(); }
});
$('#ts-test').addEventListener('click', testTranscriber);
$('#ts-remove').addEventListener('click', async () => {
  if (!confirm('Stop sending recordings to your transcriber? This Station goes back to writing transcripts itself.')) return;
  if (await saveSettings({ transcriberCode: '' }, true)) $('#ts-msg').textContent = 'Removed.';
});
['#s-al-star', '#s-al-xmtr', '#s-al-air'].forEach((id, i) => $(id).addEventListener('change', e =>
  saveSettings({ [['alertStarred', 'alertNewTransmitter', 'alertAircraft'][i]]: e.target.checked })));
function alertFields() {
  const p = { ntfyUrl: $('#s-ntfy').value.trim(), telegramChat: $('#s-tgchat').value.trim() };
  if ($('#s-tgtoken').value.trim()) p.telegramToken = $('#s-tgtoken').value.trim();
  return p;
}
$('#save-alerts').addEventListener('click', async () => {
  if (await saveSettings(alertFields(), true)) { $('#s-tgtoken').value = ''; $('#alert-msg').textContent = 'Saved.'; setTimeout(() => $('#alert-msg').textContent = '', 2500); }
});
$('#test-alert').addEventListener('click', async () => {
  if (!(await saveSettings(alertFields(), true))) return;
  $('#s-tgtoken').value = '';
  $('#alert-msg').textContent = 'Sending…';
  try { await post('/api/alert-test', {}); $('#alert-msg').textContent = 'Sent. Check your phone.'; }
  catch (e) { $('#alert-msg').textContent = e.message; }
});
$('#s-prec').addEventListener('click', e => { const b = e.target.closest('[data-p]'); if (b) saveSettings({ gridPrecise: b.dataset.p === '1' }); });
$('#s-place').addEventListener('change', e => saveSettings({ place: e.target.value.trim() }).then(poll));
$('#s-antenna').addEventListener('change', e => saveSettings({ antenna: e.target.value.trim() }));
$('#s-grid').addEventListener('change', e => setGrid(e.target.value.trim()));
$('#loc-paste').addEventListener('change', e => { const g = fromPosition(e.target.value); if (g) { e.target.value = ''; setGrid(g); } else if (e.target.value.trim()) toast('Those don’t look like map coordinates. Try something like -33.92, 18.42.'); });
$('#loc-here').addEventListener('click', () => here(g => setGrid(g)));
$('#s-share').addEventListener('change', async e => { if (!(await saveSettings({ share: e.target.checked }))) e.target.checked = false; });
$('#share-now').addEventListener('click', async () => {
  try { await post('/api/atlas-send', {}); toast('Sending…'); setTimeout(async () => { settings = await get('/api/settings'); renderSettings(); }, 4000); }
  catch (e) { toast(e.message); }
});

// ---- first run ----
let setupShown = false;
function showSetup() {
  setupShown = true;
  const def = ['fm', 'air', 'pmr', 'marine', 'vhfbiz', 'ham2m'];
  $('#su-bands').innerHTML = settings.bands.map(b => `<label class="su-band">${icon(b.id)}<span><b>${esc(b.name)}</b><small>${esc(b.subtitle)}</small></span>
    <input type="checkbox" class="switch" value="${b.id}" ${b.enabled || (!settings.bands.some(x => x.enabled) && def.includes(b.id)) ? 'checked' : ''}></label>`).join('');
  $('#su-place').value = settings.place || '';
  if (!$('#su-grid').value) $('#su-grid').value = settings.grid || '';
  $('#su-find').hidden = !(window.isSecureContext && navigator.geolocation);
  $('#su-site').href = locateUrl();
  suGrid();
  $('#su-share').checked = settings.share;
  $('#su-rx').textContent = live && live.receiverName ? `Receiver found: ${live.receiverName}.` : 'No receiver is plugged in yet. Plug one in any time and listening starts by itself.';
  $('#setup').hidden = false;
}
$('#su-done').addEventListener('click', async () => {
  const scan = $$('#su-bands input:checked').map(x => x.value);
  if (!scan.length) return toast('Pick at least one');
  const ok = await saveSettings({ scan, place: $('#su-place').value.trim(), record: +$('#su-record').value,
    grid: suGrid() || '', share: $('#su-share').checked, setupDone: true }, true);
  if (ok) { $('#setup').hidden = true; poll(); }
});
function maidenhead(lat, lon) {      // 8 characters: field, square, subsquare, extended square
  lon = Math.min(Math.max(lon + 180, 0), 359.999999); lat = Math.min(Math.max(lat + 90, 0), 179.999999);
  const sub = n => String.fromCharCode(97 + n);
  const lo2 = lon % 2, la1 = lat % 1;
  return String.fromCharCode(65 + Math.floor(lon / 20)) + String.fromCharCode(65 + Math.floor(lat / 10)) +
    Math.floor(lon % 20 / 2) + Math.floor(lat % 10) +
    sub(Math.floor(lo2 * 12)) + sub(Math.floor(la1 * 24)) +
    Math.floor(lo2 * 12 % 1 * 10) + Math.floor(la1 * 24 % 1 * 10);
}
// ---- location ----
/* A grid square (Maidenhead locator) names an area: 2 letters for a 20° × 10° field,
   2 digits for a 2° × 1° square, 2 letters for a 5′ × 2.5′ subsquare, 2 digits for a
   tenth of that. The station keeps up to 8 characters; Atlas gets 6, or 8 if chosen. */
function gridBox(g) {
  g = (g || '').trim();
  if (!/^[A-Ra-r]{2}\d{2}([A-Xa-x]{2}(\d{2})?)?$/.test(g)) return null;
  g = g.slice(0, 2).toUpperCase() + g.slice(2, 4) + g.slice(4, 6).toLowerCase() + g.slice(6);
  let lon = (g.charCodeAt(0) - 65) * 20 - 180 + +g[2] * 2, lat = (g.charCodeAt(1) - 65) * 10 - 90 + +g[3], w = 2, h = 1;
  if (g.length >= 6) { lon += (g.charCodeAt(4) - 97) * (2 / 24); lat += (g.charCodeAt(5) - 97) * (1 / 24); w = 2 / 24; h = 1 / 24; }
  if (g.length >= 8) { lon += +g[6] * (w / 10); lat += +g[7] * (h / 10); w /= 10; h /= 10; }
  return { g, lat: lat + h / 2, lon: lon + w / 2 };
}
function sizeAt(lat, wDeg, hDeg) {
  const fmt = km => km >= 10 ? Math.round(km).toLocaleString() + ' km' : km >= 1 ? km.toFixed(1) + ' km' : Math.round(km * 100) * 10 + ' m';
  return `${fmt(wDeg * 111.32 * Math.cos(lat * Math.PI / 180))} × ${fmt(hDeg * 110.57)}`;
}
// a position pasted from a maps app: "-33.92, 18.42", or a Google or Apple Maps link
function fromPosition(text) {
  const m = String(text).match(/(-?\d{1,2}\.\d+)\s*[,;\s]\s*(-?\d{1,3}\.\d+)/);
  if (!m) return null;
  const lat = +m[1], lon = +m[2];
  if (!(Math.abs(lat) <= 90 && Math.abs(lon) <= 180)) return null;
  return maidenhead(lat, lon);
}
async function setGrid(g) {
  const ok = await saveSettings({ grid: g }, true);
  if (ok) toast(g ? `Location set: ${settings.grid}` : 'Location cleared');
  return ok;
}
function here(done) {
  if (!window.isSecureContext || !navigator.geolocation)
    return toast('This page can’t ask for your location over a local address. Use the Waveglass website button, or paste a position.');
  navigator.geolocation.getCurrentPosition(p => done(maidenhead(p.coords.latitude, p.coords.longitude)),
    () => toast('The location wasn’t shared. Paste a position instead.'), { timeout: 10000, maximumAge: 3600e3 });
}
const LOCATE = 'https://erikthiart.com/waveglass/locate/';
function locateUrl() { return LOCATE + '?return=' + encodeURIComponent(location.origin + location.pathname + '#settings'); }

function renderLocation() {
  const box = gridBox(settings.grid), precise = !!settings.gridPrecise;
  const g = box ? box.g : '', lat = box ? box.lat : -34;
  const code = $('#loc-code');
  code.textContent = box ? g : 'Not set yet';
  code.className = box ? '' : 'unset';
  const sentLen = box ? Math.min(g.length, precise ? 8 : 6) : 0;
  $('#loc-size').textContent = !box ? 'Use one of the ways below.'
    : g.length < 6 ? 'Only a rough square so far (about ' + sizeAt(lat, 2, 1) + '). Set it more exactly below.'
    : `Atlas sees ${g.slice(0, sentLen)}: an area about ${sizeAt(lat, sentLen == 8 ? 2 / 240 : 2 / 24, sentLen == 8 ? 1 / 240 : 1 / 24)}.`;
  const parts = [
    [g.slice(0, 2) || 'JF', 'Field', `a region about ${sizeAt(lat, 20, 10)}`],
    [g.slice(2, 4) || '96', 'Square', `about ${sizeAt(lat, 2, 1)}`],
    [g.slice(4, 6) || 'fb', 'Subsquare', `about ${sizeAt(lat, 2 / 24, 1 / 24)}`],
    [g.slice(6, 8) || '··', 'Extended square', `about ${sizeAt(lat, 2 / 240, 1 / 240)}`],
  ];
  $('#loc-parts').innerHTML = parts.map(([c, name, size], i) =>
    `<div class="${i * 2 < sentLen ? 'sent' : ''}"><b class="${i * 2 < g.length ? '' : 'off'}">${esc(c)}</b><small><span style="color:var(--frost)">${name}</span>, ${size}</small></div>`).join('');
  $('#loc-map').innerHTML = locMap(box);
  $$('#s-prec button').forEach(b => b.classList.toggle('on', (b.dataset.p === '1') === precise));
  $('#prec-note').textContent = precise
    ? 'About 1 km: 8 characters, enough to pick out a street or a building. Fine for a station on a hill, at a club or at work.'
    : 'About 5 km: 6 characters, a neighbourhood rather than a house. Recommended.';
  const secure = window.isSecureContext && !!navigator.geolocation;
  $('#loc-here').hidden = !secure;
  $('#loc-site').href = locateUrl();
  $('#loc-how').textContent = secure ? 'Your browser asks first. Only the square is kept, never the exact position.'
    : 'Browsers only give a location to secure (https) pages, so the Waveglass website works it out on your phone or computer and sends back just the square. Nothing is stored there.';
}
function locMap(box) {
  // the square, the subsquare inside it, and the extended square inside that
  const g = box ? box.g : '';
  const sx = g.length >= 6 ? g.charCodeAt(4) - 97 : 5, sy = g.length >= 6 ? g.charCodeAt(5) - 97 : 1;
  const ex = g.length >= 8 ? +g[6] : 0, ey = g.length >= 8 ? +g[7] : 8;
  const W = 120, H = 72, X2 = 205, lat = box ? box.lat : -34;
  let s = `<rect x="0.5" y="0.5" width="${W}" height="${H}" rx="4" fill="rgba(255,255,255,.03)" stroke="rgba(255,255,255,.25)"/>`;
  for (let i = 1; i < 24; i++) s += `<path d="M${(i * W / 24).toFixed(1)} 1V${H}M1 ${(i * H / 24).toFixed(1)}H${W}" stroke="rgba(255,255,255,.05)"/>`;
  const cx = sx * W / 24, cy = H - (sy + 1) * H / 24;
  s += `<rect x="${cx}" y="${cy}" width="${W / 24}" height="${H / 24}" fill="#2ec4b6"/>`;
  s += `<path d="M${cx + W / 24} ${cy}L${X2} 0.5M${cx + W / 24} ${cy + H / 24}L${X2} ${H}" stroke="rgba(46,196,182,.35)"/>`;
  s += `<rect x="${X2 + .5}" y="0.5" width="${W}" height="${H}" rx="4" fill="rgba(46,196,182,.08)" stroke="rgba(46,196,182,.6)"/>`;
  for (let i = 1; i < 10; i++) s += `<path d="M${X2 + i * W / 10} 1V${H}M${X2 + 1} ${i * H / 10}H${X2 + W}" stroke="rgba(255,255,255,.06)"/>`;
  s += `<rect x="${X2 + ex * W / 10}" y="${H - (ey + 1) * H / 10}" width="${W / 10}" height="${H / 10}" fill="${g.length >= 8 ? '#f5f5f7' : 'rgba(255,255,255,.22)'}"/>`;
  s += `<text x="0" y="${H + 16}">Square ${g.slice(0, 4) || 'JF96'}, ${sizeAt(lat, 2, 1)}</text>`;
  s += `<text x="${X2}" y="${H + 16}">Subsquare ${g.slice(4, 6) || 'fb'}, ${sizeAt(lat, 2 / 24, 1 / 24)}</text>`;
  s += `<text x="${X2}" y="${H + 30}">each small cell ${sizeAt(lat, 2 / 240, 1 / 240)}</text>`;
  return s;
}
// back from the Waveglass website: #settings&grid=JF96fb08
function gridFromHash() {
  const m = location.hash.match(/[&?]grid=([A-Za-z0-9]{4,8})/);
  if (!m) return;
  history.replaceState(null, '', location.pathname + location.search + '#' + (location.hash.slice(1).split('&')[0] || 'settings'));
  if (live && live.setupDone) setGrid(m[1]);
  else { $('#su-grid').value = m[1]; suGrid(); }
}
function suGrid() {             // the setup's location box: a position or a square
  const v = $('#su-grid').value.trim();
  const g = fromPosition(v) || (gridBox(v) ? gridBox(v).g : null);
  $('#su-grid-out').textContent = !v ? '' : g ? `Grid square ${g}. Atlas sees ${g.slice(0, 6)}, an area about ${sizeAt(gridBox(g).lat, 2 / 24, 1 / 24)}.` : 'That isn’t a position or a grid square yet.';
  return g;
}
$('#su-grid').addEventListener('input', suGrid);
$('#su-find').addEventListener('click', () => here(g => { $('#su-grid').value = g; suGrid(); }));

// ---- remote access (the Waveglass Mac app) ----
let remote = null;
async function loadRemote() {
  try { remote = await get('/api/remote/clients'); } catch { return; }
  renderRemote();
}
function renderRemote() {
  if (!remote) return;
  const p = remote.pairing;
  $('#pair-box').hidden = !p;
  if (p) $('#pair-code').textContent = p.code.slice(0, 3) + ' ' + p.code.slice(3);
  $('#pair-start').textContent = p ? 'New code' : 'Pair a Mac';
  $('#paired').innerHTML = remote.clients.map(c => `<div class="item"><div class="lbl"><b>${esc(c.name)}</b><small>Paired ${ago(c.added)}${c.seen > c.added + 60 ? ', last used ' + ago(c.seen) : ''}</small></div>
    <div class="ctl"><button class="btn small ghost" data-forget="${esc(c.id)}" type="button">Remove</button></div></div>`).join('');
}
$('#pair-start').addEventListener('click', async () => {
  try { remote = await post('/api/remote/pair-start', {}); renderRemote(); } catch (e) { toast(e.message); }
  clearInterval(loadRemote.t);
  loadRemote.t = setInterval(() => { if (tab === 'settings') loadRemote(); }, 3000);
});
$('#paired').addEventListener('click', async e => {
  const b = e.target.closest('[data-forget]');
  if (!b || !confirm('Remove this Mac? It will need a new pairing code to connect again.')) return;
  try { await post('/api/remote/forget', { id: b.dataset.forget }); loadRemote(); } catch (err) { toast(err.message); }
});
$('#remote-resume').addEventListener('click', async () => {
  try { await post('/api/remote/resume', {}); toast('Scanning resumes in a moment.'); } catch (e) { toast(e.message); }
});

// ---- loop ----
function render() {
  renderStatus();
  if (tab === 'now') { renderTiles(); renderOnAir(); renderLatest(); renderPanos(); }
  if (tab === 'activity') renderFeed();
  if (tab === 'recordings') renderClips();
  if (tab === 'busy') renderBusy();
  if (tab === 'transmitters') renderXmtrs();
  if (tab === 'fm') renderStations();
  if (tab === 'aircraft') { renderAircraft(); renderPlanes(); }
  if (tab === 'ships') { renderShips(); renderShipLog(); }
  if (tab === 'settings') { renderSettings(); loadRemote(); }
}

async function poll() {
  try { live = await get('/api/live'); } catch { live = null; }
  renderStatus();
  if (tab === 'now') { renderOnAir(); renderPanos(); }
  if (tab === 'aircraft') renderAircraft();
  if (tab === 'ships') renderShips();
}
async function loadHistory() {
  try { hist = await get('/api/history'); } catch { return; }
  if (tab !== 'settings') render();
  if (tab === 'recordings') loadClips();
}

// ?snap renders everything before the page's load event (for headless screenshots: firefox --screenshot)
function loadNow() {
  const sync = u => { const x = new XMLHttpRequest(); x.open('GET', u, false); x.send(); return JSON.parse(x.responseText); };
  settings = sync('/api/settings'); live = sync('/api/live'); hist = sync('/api/history'); clips = sync('/api/clips');
  if (location.search.includes('setup')) { live.setupDone = false; } else setupShown = true;
  showTab(tab);
}

(async function start() {
  if (location.search.includes('snap')) { try { loadNow(); } catch {} }
  try { settings = await get('/api/settings'); } catch {}
  await Promise.all([poll(), loadHistory()]);
  showTab(tab);
  gridFromHash();
  setInterval(() => { if (!document.hidden) poll(); }, 1500);
  setInterval(() => { if (!document.hidden) loadHistory(); }, 10000);
  document.addEventListener('visibilitychange', () => { if (!document.hidden) { poll(); loadHistory(); } });
  window.addEventListener('resize', () => renderPanos());
})();
