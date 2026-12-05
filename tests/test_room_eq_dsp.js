#!/usr/bin/env node
/*
 * Room tuning analysis on a simulated room (web/js/room-eq-dsp.js): the
 * speaker is a 70 Hz high-pass, the room adds two modes (+8 dB at 52 Hz,
 * +6 dB at 110 Hz) and a deep dip at 160 Hz that moves from pass to pass.
 * The recording has latency, background noise and one pass drowned by a
 * noise burst. The fit must cut the two modes, leave the dip alone, drop the
 * noisy pass, and work at both 48 kHz and 44.1 kHz phone rates.
 */
'use strict';
const D = require('../web/js/room-eq-dsp.js');
const P = { start_hz: 20, end_hz: 16000, sweep_ms: 3000, gap_ms: 700, lead_ms: 1000, fade_ms: 20, level_dbfs: -12 };
let failures = 0;
function check(ok, what) { console.log((ok ? '  ok   ' : '  FAIL ') + what); if (!ok) failures++; }

function biquad(shape, fc, q, g, sr) {
  const A = Math.pow(10, g / 40), w = 2 * Math.PI * fc / sr, cw = Math.cos(w), al = Math.sin(w) / (2 * q);
  let b, a;
  if (shape === 'hp') { b = [(1 + cw) / 2, -(1 + cw), (1 + cw) / 2]; a = [1 + al, -2 * cw, 1 - al]; }
  else { b = [1 + al * A, -2 * cw, 1 - al * A]; a = [1 + al / A, -2 * cw, 1 - al / A]; }
  return { b0: b[0] / a[0], b1: b[1] / a[0], b2: b[2] / a[0], a1: a[1] / a[0], a2: a[2] / a[0], z1: 0, z2: 0 };
}
function run(bq, x) { const y = bq.b0 * x + bq.z1; bq.z1 = bq.b1 * x - bq.a1 * y + bq.z2; bq.z2 = bq.b2 * x - bq.a2 * y; return y; }

let seed = 7;
function rnd() { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff - 0.5; }

function simulate(sr, repeats) {
  const sweep = D.sweepSignal(P, sr), lead = Math.round(sr * P.lead_ms / 1000), period = Math.round(sr * (P.sweep_ms + P.gap_ms) / 1000);
  const latency = Math.round(0.37 * sr), n = latency + lead + repeats * period + Math.round(2 * sr);
  const out = new Float64Array(n);
  for (let k = 0; k < repeats; k++) {
    /* Each pass is a slightly different position: the dip moves and deepens. */
    const chain = [biquad('hp', 70, 0.8, 0, sr), biquad('hp', 70, 0.8, 0, sr), biquad('pk', 52, 6, 8 + rnd() * 2, sr),
      biquad('pk', 110, 4, 6 + rnd() * 2, sr), biquad('pk', 150 + rnd() * 30, 5, -10 - rnd() * 6, sr)];
    const at = latency + lead + k * period;
    for (let i = 0; i < period + Math.round(0.5 * sr) && at + i < n; i++) {
      let v = i < sweep.length ? sweep[i] * 0.25 : 0;
      for (const bq of chain) v = run(bq, v);
      out[at + i] += v;
    }
  }
  for (let i = 0; i < n; i++) out[i] += rnd() * 2e-4;
  /* Pass 4 drowned by a door slam / talking. */
  const burst = latency + lead + 4 * period;
  for (let i = 0; i < Math.round(3 * sr); i++) out[burst + i] += rnd() * 0.6;
  return Float32Array.from(out);
}

for (const sr of [48000, 44100]) {
  console.log('simulated room at ' + sr + ' Hz');
  const repeats = 8, rec = simulate(sr, repeats);
  const t = Date.now(), r = D.analyseRecording(rec, sr, P, repeats);
  check(Math.abs(r.arrival_s - 1.37) < 0.01, 'first sweep found at the right time (' + r.arrival_s.toFixed(3) + ' s)');
  check(!r.passes[4].used && r.used >= repeats - 2, 'the noisy pass is dropped (' + r.passes.map(p => p.snr_db).join(', ') + ' dB)');
  const all = D.combine([r]), grid = D.logGrid(20, 1000, 48), meas = D.smoothDb(all.power, all.binHz, grid, 12);
  const res = D.fit(grid, meas, {});
  console.log('    filters: ' + JSON.stringify(res.filters) + ' (' + (Date.now() - t) + ' ms)');
  const near = (f, lo, hi) => res.filters.find(x => x.frequency >= lo && x.frequency <= hi);
  const m52 = near(52, 45, 60), m110 = near(110, 95, 128);
  check(m52 && m52.gain_db <= -5 && m52.gain_db >= -6, '52 Hz mode is cut' + (m52 ? ' (' + m52.gain_db + ' dB)' : ''));
  check(m110 && m110.gain_db <= -3.5 && m110.gain_db >= -6, '110 Hz mode is cut' + (m110 ? ' (' + m110.gain_db + ' dB)' : ''));
  check(res.filters.every(x => x.gain_db < 0), 'no boosts by default (the 160 Hz dip is left alone)');
  check(res.filters.every(x => x.frequency >= 35 && x.frequency <= 300), 'filters stay between 35 and 300 Hz');
  const resid = grid.map((f, i) => f >= 40 && f <= 300 ? res.corrected[i] - res.target[i] : 0);
  check(Math.max(...resid) < 3, 'peaks above the room trend are under 3 dB after tuning (the 6 dB cap leaves a little of the 8-10 dB mode) (' + Math.max(...resid).toFixed(2) + ')');
  check(res.filters.length <= 5, 'at most five filters');
  const boosted = D.fit(grid, meas, { allowBoost: true });
  check(boosted.filters.every(x => x.gain_db <= 3 && (x.gain_db < 0 || x.q <= 2)), 'with boosts allowed they stay wide and at most +3 dB');
}

console.log('flat room');
{
  const grid = D.logGrid(20, 1000, 48), hp = f => D.biquadDb('high', 70, 0.8, 0, f, 48000);
  /* A 4th-order 70 Hz high-pass (two 2nd-order sections) as the speaker. */
  const meas = grid.map(f => { const w = f / 70, m2 = 1 / Math.sqrt(Math.pow(1 - w * w, 2) + Math.pow(w / 0.8, 2)); return 2 * 20 * Math.log10(m2 * w * w); });
  void hp;
  check(D.fit(grid, meas, {}).filters.length === 0, 'a speaker roll-off alone needs no filters');
}
console.log('engine response matches the C stage');
{
  /* speaker_room.h test: -8 dB at the centre of a 63 Hz Q5 cut. */
  check(Math.abs(D.filtersDb([{ frequency: 63, q: 5, gain_db: -8 }], [63])[0] + 8) < 0.05, 'peaking filter is -8 dB at its centre');
}
console.log('the speaker\'s own bass is not room boom (Echo at volume 20, one real 70 Hz mode)');
{
  /* What the phone hears on a Gen 2 Echo: its 4th-order roll-off, the
     engine's voicing at volume 20 (a +12 dB designed bass lift), and one room
     mode of +6 dB at 70 Hz. The page takes the voicing out before fitting. */
  const grid = D.logGrid(20, 1000, 48), voice = D.voicingDb('radar', 20, grid);
  const rolloff = f => { const w = f / 55, m2 = 1 / Math.sqrt(Math.pow(1 - w * w, 2) + Math.pow(w / 0.8, 2)); return 2 * 20 * Math.log10(m2 * w * w); };
  const heard = grid.map((f, i) => rolloff(f) + voice[i] + D.biquadDb('peak', 70, 5, 6, f, 48000));
  check(voice[grid.findIndex(f => f >= 80)] > 10 && Math.abs(voice[grid.findIndex(f => f >= 1000)]) < 4, 'voicing at volume 20 lifts the bass by over 10 dB (' + voice[grid.findIndex(f => f >= 80)].toFixed(1) + ' dB at 80 Hz)');
  const loud = D.voicingDb('radar', 90, grid);
  check(loud[grid.findIndex(f => f >= 80)] < voice[grid.findIndex(f => f >= 80)] - 3, 'the lift shrinks at high volume');
  const old = D.fit(grid, heard, { fHi: 500, maxFilters: 8, threshold: 1.5, maxCut: 12, maxTotalCut: 99, qMax: 10 });
  const fixed = D.fit(grid, heard.map((v, i) => v - voice[i]), {});
  const depth = r => Math.min(...D.filtersDb(r.filters, grid).filter((_, i) => grid[i] >= 40 && grid[i] <= 300));
  const cutAt = (r, f) => D.filtersDb(r.filters, [f])[0];
  console.log('    before: ' + JSON.stringify(old.filters));
  console.log('    after:  ' + JSON.stringify(fixed.filters));
  check(cutAt(old, 107) <= -2.5, 'the old fit also cut the designed bass at 107 Hz, where the room has no mode (' + cutAt(old, 107).toFixed(1) + ' dB)');
  check(Math.abs(cutAt(fixed, 107)) < 1.5, 'the fix leaves 107 Hz nearly alone (' + cutAt(fixed, 107).toFixed(1) + ' dB)');
  check(cutAt(fixed, 70) <= -3.5 && cutAt(fixed, 70) >= -6.1, 'the fix cuts the real 70 Hz mode (' + cutAt(fixed, 70).toFixed(1) + ' dB)');
  check(Math.abs(cutAt(fixed, 150)) < 1 && Math.abs(cutAt(fixed, 260)) < 0.5 && Math.abs(cutAt(fixed, 350)) < 0.5, 'and leaves 150-350 Hz alone');
  check(depth(fixed) >= -6.05, 'no more than 6 dB cut anywhere');
  const half = D.scaleFilters(fixed.filters, 0.5);
  check(Math.abs(D.filtersDb(half, [70])[0] - cutAt(fixed, 70) / 2) < 0.6, 'Gentle is half the cut (' + D.filtersDb(half, [70])[0].toFixed(1) + ' dB)');
}
console.log('the cut caps hold on a boomy room');
{
  const grid = D.logGrid(20, 1000, 48);
  const meas = grid.map(f => D.biquadDb('peak', 60, 4, 14, f, 48000) + D.biquadDb('peak', 64, 6, 10, f, 48000) + D.biquadDb('peak', 420, 6, 8, f, 48000));
  const r = D.fit(grid, meas, {});
  const h = D.filtersDb(r.filters, grid);
  check(Math.min(...h) >= -6.05 && r.filters.every(x => x.gain_db >= -6 && x.q <= 6 && x.frequency <= 300) && r.filters.length <= 5,
    'every filter and their sum stay within 6 dB, Q 6, 300 Hz and five filters (' + JSON.stringify(r.filters) + ')');
}
console.log('which Echo is nearest');
{
  /* Same numbers as src/room_eq.h (tests/test_audiod_review.c checks the C side). */
  check([0, 1, 2, 3, 4, 5, 6, 7].map(t => D.identHz(2, 3, t)).join(',') === '1250,1625,2000,2375,2750,3125,3500,3875' &&
        [0, 1, 2, 3, 4, 5, 6, 7].map(t => D.identHz(4, 7, t)).join(',') === '1214,1589,1964,2339,2714,3089,3464,3839',
        'identifying tones match audiod');
  let seed = 7;
  const rnd = () => { seed = (seed + 0x6D2B79F5) | 0; let t = Math.imul(seed ^ (seed >>> 15), 1 | seed); t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t; return ((t ^ (t >>> 14)) >>> 0) / 4294967296; };
  const record = (sr, slots, gains) => {
    const n = Math.round(sr * 3.2), out = new Float32Array(n), I = D.IDENT;
    for (let i = 0; i < n; i++) out[i] = (rnd() - 0.5) * 2 * 0.003 + 0.02 * Math.sin(2 * Math.PI * 60 * i / sr);
    gains.forEach((g, s) => {
      if (g === null) return;
      const start = Math.round(sr * (0.2 + 0.6 * rnd())), len = Math.round(sr * I.tone_ms / 1000), fade = sr * I.fade_ms / 1000;
      for (let t = 0; t < I.tones; t++) {
        /* Room colouring: each tone of a comb lands up to 6 dB high or low. */
        const a = Math.pow(10, (g + (rnd() - 0.5) * 12 - 18) / 20) / I.tones, w = 2 * Math.PI * D.identHz(s, slots, t) / sr, ph = rnd() * 6.28;
        for (let i = 0; i < len && start + i < n; i++) {
          const e = i < fade ? 0.5 - 0.5 * Math.cos(Math.PI * i / fade) : i > len - fade ? 0.5 - 0.5 * Math.cos(Math.PI * (len - i) / fade) : 1;
          out[start + i] += a * e * Math.sin(w * i + ph);
        }
      }
    });
    return out;
  };
  for (const sr of [48000, 44100]) {
    const r = D.identScores(record(sr, 3, [-14, 0, -25]), sr, 3);
    check(r[0].slot === 1 && r[0].db - r[1].db >= 8 && r[1].slot === 0, sr + ' Hz: the near Echo wins clearly (' + r.map(x => x.slot + ':' + x.db.toFixed(1)).join(' ') + ')');
    const r8 = D.identScores(record(sr, 8, [-20, -30, -12, null, -40, 0, -18, -24]), sr, 8);
    check(r8[0].slot === 5 && r8[1].slot === 2, sr + ' Hz: eight Echos, nearest found');
    const quiet = D.identScores(record(sr, 3, [null, null, null]), sr, 3);
    check(quiet[0].db < 12, sr + ' Hz: no Echo heard scores under 12 dB (' + quiet[0].db.toFixed(1) + ')');
  }
}
if (failures) { console.log(failures + ' failure(s)'); process.exit(1); }
console.log('room eq dsp: ok');
