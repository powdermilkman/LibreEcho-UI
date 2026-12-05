/*
 * Room tuning page (web/room-eq.html). The analysis lives in room-eq-dsp.js;
 * this file is the recorder, the plot and the device transport. The transport
 * is an object { getState(), startSweep(repeats), stopSweep(), apply(change) }
 * so a page served elsewhere (Home Assistant) can reuse everything here by
 * setting window.RoomEqTransport before this script runs. The default talks to
 * the Echo's own HTTP API with the control centre's session.
 *
 * A transport that knows several Echos adds three optional methods, and the
 * page then asks "Which Echo?" before measuring:
 *   listEchos()     -> [{ id, name }]
 *   identify(list)  makes every Echo in list (at most 8) play its identifying
 *                   chord at once: list[i] gets slot i of list.length
 *                   (POST /api/v1/audio/room/ident or the ESPHome room_ident
 *                   action); resolves once all have been asked
 *   select(id)      points getState/startSweep/stopSweep/apply at that Echo
 * and optionally current() -> id of an Echo already chosen.
 *
 * getState() may also return voicing_volume (the volume the sweep plays at)
 * and profile ('radar' or 'biscuit'), so the analysis can take the speaker's
 * own volume-dependent bass lift out of the measurement; without them it
 * assumes radar at volume 50 or below.
 */
(function () {
  'use strict';
  const D = self.RoomEqDsp;
  const $ = s => document.querySelector(s);

  function httpTransport() {
    let csrf = '';
    const token = (() => { try { return sessionStorage.getItem('libreecho-token') || ''; } catch (_) { return ''; } })();
    async function call(path, opt) {
      const o = opt || {}, method = (o.method || 'GET').toUpperCase();
      const headers = { Accept: 'application/json' };
      if (token) headers.Authorization = 'Bearer ' + token;
      if (o.body) headers['Content-Type'] = 'application/json';
      if (method !== 'GET') headers['X-LibreEcho-CSRF'] = csrf;
      const res = await fetch('/api/v1' + path, { method, headers, body: o.body ? JSON.stringify(o.body) : undefined });
      let body;
      try { body = await res.json(); } catch (_) { throw new Error('The Echo returned an unreadable response'); }
      if (res.status === 401) { const e = new Error('Sign in is required'); e.signin = true; throw e; }
      if (!res.ok || !body.ok) throw new Error((body.error && body.error.message) || 'Request failed (' + res.status + ')');
      return body.data;
    }
    return {
      async init() {
        const c = await call('/config');
        csrf = c.csrf_token || '';
        if ((c.authentication === 'users' || c.authentication === 'bearer-token') && !token) { const e = new Error('Sign in is required'); e.signin = true; throw e; }
      },
      async getState() {
        const [room, audio] = await Promise.all([call('/audio/room'), call('/audio').catch(() => ({}))]);
        /* reply_volume is the level a reply-class sound like the sweep plays
           at (the master volume unless a separate reply volume is set). */
        return { enabled: room.enabled, filters: room.filters, sweep: room.sweep, owner_eq: audio.eq || null,
          voicing_volume: typeof audio.reply_volume === 'number' ? audio.reply_volume : audio.volume, profile: audio.speaker_profile || null };
      },
      startSweep: repeats => call('/audio/room/sweep', { method: 'POST', body: { repeats } }),
      stopSweep: () => call('/audio/room/sweep', { method: 'DELETE' }),
      apply: change => call('/audio/room', { method: 'PUT', body: change })
    };
  }

  const transport = self.RoomEqTransport || httpTransport();
  const page = { state: null, rounds: [], recording: null, result: null };

  function setStatus(text, kind) {
    $('#room-state').textContent = text;
    $('#room-state-dot').className = 'room-dot' + (kind ? ' ' + kind : '');
  }
  function progress(text) { $('#room-progress').textContent = text || ''; }
  function meter(level) {
    const bar = $('#room-meter-bar'), db = 20 * Math.log10(level + 1e-9), step = Math.max(0, Math.min(10, Math.round((db + 60) / 6)));
    bar.className = 'w' + step + (db > -1 ? ' hot' : '');
  }

  function describeCurrent() {
    const s = page.state;
    if (!s) return;
    const n = (s.filters || []).length;
    $('#room-current-text').textContent = n
      ? n + ' filter' + (n === 1 ? '' : 's') + ': ' + s.filters.map(f => Math.round(f.frequency) + ' Hz ' + (f.gain_db > 0 ? '+' : '') + f.gain_db + ' dB').join(', ') + '.'
      : 'No room tuning yet.';
    const box = $('#room-enabled');
    box.checked = !!s.enabled;
    box.disabled = !n;
  }

  async function refresh() {
    page.state = await transport.getState();
    describeCurrent();
  }

  /* ---- Which Echo? ---- */
  const multi = () => page.echos && page.echos.length > 1;
  const echoName = id => { const e = (page.echos || []).find(x => x.id === id); return e ? e.name : 'this Echo'; };
  function whichNote(text) { $('#room-which-note').textContent = text || ''; }
  function setReady(ready) {
    $('#room-measure').disabled = !ready;
    if (!ready) setStatus('Pick the Echo to tune first', '');
  }

  async function selectEcho(id) {
    $('#room-echo').value = id;
    await transport.select(id);
    page.selected = id;
    page.rounds = []; page.result = null;
    $('#room-result').hidden = true; progress('');
    await refresh();
    setStatus((page.state.sweep && page.state.sweep.playing ? 'A sweep is already playing on ' : 'Ready to tune ') + echoName(id), 'ok');
    setReady(true);
  }

  async function find() {
    const ident = (page.state && page.state.ident) || D.IDENT, all = page.echos, scores = [];
    let mic;
    $('#room-find').disabled = true; $('#room-measure').disabled = true;
    try {
      whichNote('Starting the microphone…');
      mic = await openMic();
      page.recording = mic;
      /* Up to eight Echos chime together; more take turns in groups. */
      for (let at = 0; at < all.length; at += ident.slots_max) {
        const group = all.slice(at, at + ident.slots_max);
        whichNote('Listening for ' + (all.length > ident.slots_max ? 'Echos ' + (at + 1) + '-' + (at + group.length) : 'the Echos') + '…');
        const from = mic.mark();
        await transport.identify(group);
        await sleep(ident.tone_ms + 1200);
        const heard = D.identScores(mic.since(from), mic.rate, group.length, ident);
        heard.forEach(h => scores.push({ id: group[h.slot].id, db: h.db }));
      }
      mic.stop(); page.recording = null;
      scores.sort((a, b) => b.db - a.db);
      const best = scores[0], next = scores[1];
      if (!best || best.db < 15) { whichNote('No Echo was heard clearly. Turn them up a little or move closer, then try again, or choose one below.'); return; }
      await selectEcho(best.id);
      whichNote(next && best.db - next.db < 6
        ? echoName(best.id) + ' was loudest, but ' + echoName(next.id) + ' was close behind. Check it is the one you mean.'
        : 'Found ' + echoName(best.id) + '.');
    } catch (e) {
      if (page.recording) { page.recording.stop(); page.recording = null; }
      whichNote(e.name === 'NotAllowedError' ? 'Allow this page to use the microphone, then try again.' : e.message);
    } finally {
      $('#room-find').disabled = false;
      $('#room-measure').disabled = !page.selected;
    }
  }

  async function setupWhich() {
    page.echos = transport.listEchos ? await transport.listEchos() : null;
    if (!multi()) {
      if (page.echos && page.echos.length === 1 && transport.select) { await transport.select(page.echos[0].id); page.selected = page.echos[0].id; }
      return true;
    }
    const sel = $('#room-echo');
    sel.textContent = '';
    const none = document.createElement('option');
    none.value = ''; none.textContent = 'Choose an Echo';
    sel.appendChild(none);
    for (const e of page.echos) { const o = document.createElement('option'); o.value = e.id; o.textContent = e.name; sel.appendChild(o); }
    sel.onchange = () => sel.value && selectEcho(sel.value).catch(e => whichNote(e.message));
    $('#room-find').onclick = find;
    $('#room-which').hidden = false;
    const current = transport.current ? transport.current() : '';
    if (current && page.echos.some(e => e.id === current)) { await selectEcho(current); return false; }
    return false;
  }

  /* Record from the microphone with the browser's voice processing off. */
  async function openMic() {
    const stream = await navigator.mediaDevices.getUserMedia({ audio: { echoCancellation: false, noiseSuppression: false, autoGainControl: false, channelCount: 1 } });
    const track = stream.getAudioTracks()[0];
    try { await track.applyConstraints({ echoCancellation: false, noiseSuppression: false, autoGainControl: false }); } catch (_) { /* best effort */ }
    const settings = track.getSettings ? track.getSettings() : {};
    const Ctx = self.AudioContext || self.webkitAudioContext, ctx = new Ctx();
    if (ctx.state === 'suspended') await ctx.resume();
    const src = ctx.createMediaStreamSource(stream), node = ctx.createScriptProcessor(4096, 1, 1), chunks = [];
    let peak = 0, clipped = 0;
    node.onaudioprocess = e => {
      const x = e.inputBuffer.getChannelData(0), copy = new Float32Array(x.length);
      let p = 0;
      for (let i = 0; i < x.length; i++) { copy[i] = x[i]; const a = Math.abs(x[i]); if (a > p) p = a; if (a >= 0.999) clipped++; }
      chunks.push(copy);
      peak = Math.max(peak, p);
      meter(p);
    };
    const sink = ctx.createGain();
    sink.gain.value = 0;
    src.connect(node); node.connect(sink); sink.connect(ctx.destination);
    const total = () => chunks.reduce((s, c) => s + c.length, 0);
    return {
      rate: ctx.sampleRate,
      /* Sample count so far, and everything recorded since such a mark. */
      mark: total,
      since(from) {
        const out = new Float32Array(Math.max(0, total() - from));
        let at = 0, o = 0;
        for (const c of chunks) {
          const a = Math.max(0, from - at), b = c.length;
          if (a < b) { out.set(c.subarray(a, b), o); o += b - a; }
          at += c.length;
        }
        return out;
      },
      processed: settings.echoCancellation === true || settings.noiseSuppression === true || settings.autoGainControl === true,
      peak: () => peak,
      clipped: () => clipped,
      stop() {
        node.disconnect(); src.disconnect(); sink.disconnect();
        stream.getTracks().forEach(t => t.stop());
        ctx.close();
        const n = chunks.reduce((s, c) => s + c.length, 0), out = new Float32Array(n);
        let o = 0;
        for (const c of chunks) { out.set(c, o); o += c.length; }
        meter(0);
        return out;
      }
    };
  }

  const sleep = ms => new Promise(r => setTimeout(r, ms));

  async function measure() {
    await refresh().catch(() => {});
    const p = page.state.sweep, repeats = p.repeats_default;
    const total = p.lead_ms + repeats * (p.sweep_ms + p.gap_ms) + 2500;
    let mic;
    $('#room-measure').disabled = true;
    $('#room-cancel').hidden = false;
    page.cancelled = false;
    try {
      setStatus('Listening', 'busy');
      progress('Starting the microphone…');
      mic = await openMic();
      page.recording = mic;
      await sleep(300);
      await transport.startSweep(repeats);
      const started = Date.now();
      while (Date.now() - started < total && !page.cancelled) {
        const left = Math.max(0, Math.ceil((total - (Date.now() - started)) / 1000));
        progress('Walk slowly around the seats, moving the phone up and down. ' + left + ' s left.');
        await sleep(250);
      }
      const rec = mic.stop();
      page.recording = null;
      if (page.cancelled) { progress('Stopped.'); setStatus('Ready', 'ok'); return; }
      progress('Working it out…');
      await sleep(30);
      if (mic.clipped() > 32) throw new Error('The recording clipped. Turn the Echo down a little and measure again.');
      if (mic.peak() < 0.003) throw new Error('The phone heard almost nothing. Turn the Echo up and check this page may use the microphone.');
      const r = D.analyseRecording(rec, mic.rate, p, repeats);
      if (!r.used) throw new Error('No pass was clear enough (too much noise, or the sweep was not heard). Make the room quieter or turn the Echo up, then try again.');
      r.voicing_volume = page.state.voicing_volume;
      r.profile = page.state.profile;
      page.rounds.push(r);
      const dropped = r.passes.filter(x => !x.used).length;
      progress('Used ' + r.used + ' of ' + repeats + ' passes' + (dropped ? ' (' + dropped + ' too noisy)' : '') + '.' +
        (mic.processed ? ' Note: this browser kept some voice processing on, which can blur the result.' : ''));
      analyse();
      setStatus('Measured', 'ok');
    } catch (e) {
      if (page.recording) { page.recording.stop(); page.recording = null; }
      setStatus(e.name === 'NotAllowedError' ? 'Microphone blocked' : 'Measurement failed', 'bad');
      progress(e.name === 'NotAllowedError' ? 'Allow this page to use the microphone, then try again.' : e.message);
      transport.stopSweep().catch(() => {});
    } finally {
      $('#room-measure').disabled = false;
      $('#room-cancel').hidden = true;
    }
  }

  function analyse() {
    const all = D.combine(page.rounds);
    if (!all) return;
    const fitGrid = D.logGrid(20, 1000, 48), plotGrid = D.logGrid(20, 16000, 24);
    /* Take out the equalisers that were running while measuring, so the
       fit sees the speaker and room alone. */
    const s = page.state, active = s.enabled ? s.filters || [] : [];
    /* ...and the speaker's own volume-dependent bass lift, which is part of
       its designed sound, not the room's. */
    const first = page.rounds[0] || {};
    const undo = g => { const a = D.filtersDb(active, g), b = D.ownerEqDb(s.owner_eq, g), c = D.voicingDb(first.profile, first.voicing_volume, g); return a.map((v, i) => v + b[i] + c[i]); };
    const u1 = undo(fitGrid), u2 = undo(plotGrid);
    const meas = D.smoothDb(all.power, all.binHz, fitGrid, 12).map((v, i) => v - u1[i]);
    const plot = D.smoothDb(all.power, all.binHz, plotGrid, 6).map((v, i) => v - u2[i]);
    const full = D.fit(fitGrid, meas, { allowBoost: $('#room-allow-boost').checked });
    const strength = Number($('#room-strength').value) || 0.5, filters = D.scaleFilters(full.filters, strength), h = D.filtersDb(filters, fitGrid);
    const res = { filters, target: full.target, corrected: meas.map((v, i) => v + h[i]) };
    page.result = res;
    draw(fitGrid, meas, res, plotGrid, plot);
    const rows = $('#room-filter-rows');
    rows.textContent = '';
    for (const f of res.filters) {
      const tr = document.createElement('tr');
      [Math.round(f.frequency) + ' Hz', (f.gain_db > 0 ? '+' : '') + f.gain_db.toFixed(1) + ' dB', f.q.toFixed(1)].forEach(t => { const td = document.createElement('td'); td.textContent = t; tr.appendChild(td); });
      rows.appendChild(tr);
    }
    $('#room-filter-table').hidden = !res.filters.length;
    const worst = Math.max(0, ...fitGrid.map((f, i) => f >= 35 && f <= 500 ? meas[i] - res.target[i] : 0));
    $('#room-summary').textContent = res.filters.length
      ? 'Your room adds up to ' + worst.toFixed(1) + ' dB of boom. ' + res.filters.length + ' filter' + (res.filters.length === 1 ? '' : 's') + ' will even it out. Measured ' + all.used + ' passes in ' + page.rounds.length + ' round' + (page.rounds.length === 1 ? '' : 's') + '.'
      : 'Your room is already even in the bass. Nothing needs changing.';
    $('#room-apply').disabled = !res.filters.length;
    $('#room-result').hidden = false;
  }

  function draw(fitGrid, meas, res, plotGrid, plot) {
    const c = $('#room-plot'), g = c.getContext('2d'), W = c.width, H = c.height, padL = 40, padB = 26;
    const css = getComputedStyle(document.documentElement), muted = css.getPropertyValue('--auth-muted').trim() || '#9ba6b8', line = css.getPropertyValue('--auth-line').trim() || 'rgba(255,255,255,.12)';
    /* Centre on the mean level between 100 and 1000 Hz. */
    const ref = (() => { let s = 0, n = 0; plotGrid.forEach((f, i) => { if (f >= 100 && f <= 1000) { s += plot[i]; n++; } }); return n ? s / n : 0; })();
    const x = f => padL + (W - padL - 8) * Math.log(f / 20) / Math.log(16000 / 20), y = db => 10 + (H - padB - 10) * (1 - (db - ref + 24) / 36);
    g.clearRect(0, 0, W, H);
    g.font = '12px system-ui, sans-serif';
    g.fillStyle = muted; g.strokeStyle = line; g.lineWidth = 1;
    for (const f of [20, 50, 100, 200, 500, 1000, 2000, 5000, 10000]) {
      g.beginPath(); g.moveTo(x(f), 10); g.lineTo(x(f), H - padB); g.stroke();
      g.fillText(f >= 1000 ? f / 1000 + 'k' : String(f), x(f) - 8, H - 8);
    }
    for (let d = -24; d <= 12; d += 6) { g.beginPath(); g.moveTo(padL, y(ref + d)); g.lineTo(W - 8, y(ref + d)); g.stroke(); g.fillText((d > 0 ? '+' : '') + d, 6, y(ref + d) + 4); }
    g.fillStyle = 'rgba(88,201,243,.08)';
    g.fillRect(x(35), 10, x(500) - x(35), H - padB - 10);
    const path = (grid, vals, colour, width) => { g.strokeStyle = colour; g.lineWidth = width; g.beginPath(); grid.forEach((f, i) => { const yy = Math.max(4, Math.min(H - padB, y(vals[i]))); i ? g.lineTo(x(f), yy) : g.moveTo(x(f), yy); }); g.stroke(); };
    path(plotGrid, plot, '#9ba6b8', 1.5);
    path(fitGrid, res.target, '#58c9f3', 2);
    path(fitGrid, res.corrected, '#48d876', 2.5);
  }

  async function apply(change, done) {
    try {
      await transport.apply(change);
      await refresh();
      if (done) progress(done);
    } catch (e) { progress(e.message); }
  }

  async function start() {
    if (!self.isSecureContext || !navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
      const link = $('#room-https-link'), url = 'https://' + location.hostname + ':8443' + location.pathname;
      link.href = url; link.textContent = url;
      $('#room-insecure').hidden = false;
      return;
    }
    let ready;
    try {
      if (transport.init) await transport.init();
      ready = await setupWhich();
      if (ready) await refresh();
    } catch (e) {
      if (e.signin) { $('#room-signin').hidden = false; return; }
      $('#room-main').hidden = false;
      setStatus('Echo not reachable', 'bad');
      progress(e.message);
      return;
    }
    $('#room-main').hidden = false;
    if (ready) setStatus(page.state.sweep.playing ? 'A sweep is already playing' : 'Ready', 'ok');
    else if (!page.selected) setReady(false);
    $('#room-measure').onclick = measure;
    $('#room-again').onclick = measure;
    $('#room-cancel').onclick = () => { page.cancelled = true; transport.stopSweep().catch(() => {}); };
    $('#room-reset').onclick = () => { page.rounds = []; page.result = null; $('#room-result').hidden = true; progress(''); };
    $('#room-allow-boost').onchange = analyse;
    $('#room-strength').onchange = analyse;
    $('#room-apply').onclick = () => page.result && apply({ enabled: true, filters: page.result.filters }, 'Applied. Play some music and flip Room tuning off and on to compare.');
    $('#room-enabled').onchange = e => apply({ enabled: e.target.checked }, e.target.checked ? 'Room tuning is on.' : 'Room tuning is off.');
  }

  self.RoomEqPage = { httpTransport };
  start();
})();
