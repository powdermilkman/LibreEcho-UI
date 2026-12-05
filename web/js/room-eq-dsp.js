/*
 * Room tuning analysis: pure functions, no DOM and no device API, so the same
 * file runs on the Echo's own page, on a page Home Assistant serves, and
 * under Node for tests (tests/test_room_eq_dsp.js).
 *
 * Pipeline: the Echo plays `repeats` exponential sine sweeps (contract in
 * src/room_eq.h and GET /api/v1/audio/room "sweep"); the phone records them
 * while it moves. Each pass is deconvolved against the regenerated sweep, its
 * impulse response windowed, and its power spectrum level-normalised; passes
 * with a poor signal-to-noise ratio are dropped and the rest power-averaged
 * (spatial averaging, as Sonos Trueplay does). Up to eight peaking cuts are
 * fitted between 35 and 500 Hz against the room's own trend (a peak-clipped
 * octave smoothing of the response), so a phone microphone's tilt and the
 * speaker's own roll-off are not "corrected". Dips are never filled unless
 * boosts are explicitly allowed, and then only wide ones by at most +3 dB.
 */
(function (root) {
  'use strict';

  const ENGINE_RATE = 48000;

  function nextPow2(n) { let p = 1; while (p < n) p <<= 1; return p; }

  /* In-place iterative radix-2 FFT; inverse when inv is true (scaled 1/N). */
  function fft(re, im, inv) {
    const n = re.length;
    for (let i = 1, j = 0; i < n; i++) {
      let bit = n >> 1;
      for (; j & bit; bit >>= 1) j ^= bit;
      j ^= bit;
      if (i < j) { let t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (let len = 2; len <= n; len <<= 1) {
      const ang = (inv ? 2 : -2) * Math.PI / len, wr = Math.cos(ang), wi = Math.sin(ang), half = len >> 1;
      for (let i = 0; i < n; i += len) {
        let cr = 1, ci = 0;
        for (let k = 0; k < half; k++) {
          const a = i + k, b = a + half;
          const xr = re[b] * cr - im[b] * ci, xi = re[b] * ci + im[b] * cr;
          re[b] = re[a] - xr; im[b] = im[a] - xi; re[a] += xr; im[a] += xi;
          const t = cr * wr - ci * wi; ci = cr * wi + ci * wr; cr = t;
        }
      }
    }
    if (inv) for (let i = 0; i < n; i++) { re[i] /= n; im[i] /= n; }
  }

  /* The sweep exactly as audiod plays it (room_sweep_sample), at rate sr. */
  function sweepSignal(p, sr) {
    const seconds = p.sweep_ms / 1000, n = Math.round(sr * seconds), fade = sr * p.fade_ms / 1000;
    const rate = Math.log(p.end_hz / p.start_hz), out = new Float64Array(n);
    for (let i = 0; i < n; i++) {
      const t = i / sr;
      let g = 1;
      if (i < fade) g = 0.5 - 0.5 * Math.cos(Math.PI * i / fade);
      else if (i > n - fade) g = 0.5 - 0.5 * Math.cos(Math.PI * (n - i) / fade);
      out[i] = g * Math.sin(2 * Math.PI * p.start_hz * seconds / rate * (Math.exp(t * rate / seconds) - 1));
    }
    return out;
  }

  /* Cache of the sweep spectrum per FFT size. */
  function sweepSpectrum(sweep, n, cache) {
    if (cache[n]) return cache[n];
    const re = new Float64Array(n), im = new Float64Array(n);
    re.set(sweep);
    fft(re, im, false);
    let peak = 0;
    for (let i = 0; i < n; i++) peak = Math.max(peak, re[i] * re[i] + im[i] * im[i]);
    return (cache[n] = { re, im, eps: peak * 1e-4 });
  }

  /* Impulse response of seg against the sweep (regularised division). */
  function deconvolve(seg, sweep, cache) {
    const n = nextPow2(seg.length + sweep.length), x = sweepSpectrum(sweep, n, cache);
    const re = new Float64Array(n), im = new Float64Array(n);
    re.set(seg);
    fft(re, im, false);
    for (let i = 0; i < n; i++) {
      const d = x.re[i] * x.re[i] + x.im[i] * x.im[i] + x.eps;
      const r = (re[i] * x.re[i] + im[i] * x.im[i]) / d, q = (im[i] * x.re[i] - re[i] * x.im[i]) / d;
      re[i] = r; im[i] = q;
    }
    fft(re, im, true);
    return re;
  }

  function peakIndex(h, from, to) {
    let best = from, v = -1;
    for (let i = Math.max(0, from); i < Math.min(h.length, to); i++) { const a = Math.abs(h[i]); if (a > v) { v = a; best = i; } }
    return best;
  }

  function meanSquare(h, from, to) {
    let s = 0, n = 0;
    for (let i = Math.max(0, from); i < Math.min(h.length, to); i++) { s += h[i] * h[i]; n++; }
    return n ? s / n : 0;
  }

  /*
   * Analyse one recording (Float32Array/Float64Array at sr) of `repeats`
   * sweeps. Returns { passes:[{snr_db, used}], used, binHz, power } where
   * power is the level-normalised average power spectrum of the used passes
   * (null when none), or throws when no sweep is found at all.
   */
  function analyseRecording(rec, sr, p, repeats, opts) {
    const o = Object.assign({ windowMs: 400, minSnrDb: 15, maxSnrDropDb: 20, specSize: 0 }, opts || {});
    const sweep = sweepSignal(p, sr), cache = {}, S = sweep.length;
    const period = Math.round(sr * (p.sweep_ms + p.gap_ms) / 1000);
    /* Find the first pass: it starts after the lead silence plus whatever
       latency the network and the engine add; search generously. */
    const searchLen = Math.min(rec.length, Math.round(sr * (p.lead_ms / 1000 + 4)) + S);
    const h0 = deconvolve(rec.subarray(0, searchLen), sweep, cache);
    const t0 = peakIndex(h0, 0, searchLen - S + Math.round(0.5 * sr));
    if (Math.abs(h0[t0]) < 1e-9) throw new Error('No sweep was heard. Is the Echo playing and the volume up?');
    const pre = Math.round(0.05 * sr), tail = Math.round(0.8 * sr), win = Math.round(sr * o.windowMs / 1000);
    const m = o.specSize || nextPow2(Math.max(win * 2, Math.round(sr / 1.5)));
    const binHz = sr / m, passes = [], sum = new Float64Array(m / 2 + 1);
    let used = 0;
    for (let k = 0; k < repeats; k++) {
      const start = t0 + k * period - pre, len = S + tail;
      if (start < 0 || start + len > rec.length) { passes.push({ snr_db: -Infinity, used: false, missing: true }); continue; }
      const h = deconvolve(rec.subarray(start, start + len), sweep, cache);
      const at = peakIndex(h, 0, Math.round(0.25 * sr));
      const sig = meanSquare(h, at, at + Math.round(0.05 * sr));
      const noise = meanSquare(h, at + Math.round(0.5 * sr), at + Math.round(0.75 * sr));
      const snr = 10 * Math.log10((sig + 1e-30) / (noise + 1e-30));
      /* Window: 3 ms before the direct sound, half-Hann fade over the last
         quarter, so the room's low-frequency build-up is kept. */
      const re = new Float64Array(m), im = new Float64Array(m), lead = Math.round(0.003 * sr), fade = Math.round(win / 4);
      for (let i = 0; i < win && at - lead + i < h.length; i++) {
        const j = at - lead + i;
        if (j < 0) continue;
        let g = 1;
        if (i < lead) g = 0.5 - 0.5 * Math.cos(Math.PI * i / lead);
        else if (i > win - fade) g = 0.5 + 0.5 * Math.cos(Math.PI * (i - (win - fade)) / fade);
        re[i] = h[j] * g;
      }
      fft(re, im, false);
      /* Level-normalised (200 Hz-2 kHz), so a pass close to the Echo does
         not outweigh one across the room. */
      const pw = new Float64Array(m / 2 + 1);
      let ref = 0, refN = 0;
      for (let i = 0; i <= m / 2; i++) {
        pw[i] = re[i] * re[i] + im[i] * im[i];
        const f = i * binHz;
        if (f >= 200 && f <= 2000) { ref += pw[i]; refN++; }
      }
      ref = refN && ref > 0 ? ref / refN : 1;
      for (let i = 0; i <= m / 2; i++) pw[i] /= ref;
      passes.push({ snr_db: Math.round(snr * 10) / 10, used: snr >= o.minSnrDb, pw });
    }
    /* A pass far noisier than the others (someone talked, a door shut) is
       dropped even when its own ratio would pass. */
    const snrs = passes.filter(x => isFinite(x.snr_db)).map(x => x.snr_db).sort((a, b) => a - b);
    const median = snrs.length ? snrs[Math.floor(snrs.length / 2)] : 0;
    for (const pass of passes) {
      const pw = pass.pw;
      delete pass.pw;
      if (!pw) continue;
      if (pass.snr_db < median - o.maxSnrDropDb) pass.used = false;
      if (!pass.used) continue;
      for (let i = 0; i < pw.length; i++) sum[i] += pw[i];
      used++;
    }
    if (used) for (let i = 0; i < sum.length; i++) sum[i] /= used;
    return { passes, used, binHz, power: used ? sum : null, arrival_s: t0 / sr };
  }

  /* Combine several analyses (rounds) by pass-weighted power averaging. */
  function combine(rounds) {
    const ok = rounds.filter(r => r && r.power);
    if (!ok.length) return null;
    const n = ok[0].power.length, out = new Float64Array(n);
    let total = 0;
    for (const r of ok) {
      if (r.power.length !== n) continue;
      for (let i = 0; i < n; i++) out[i] += r.power[i] * r.used;
      total += r.used;
    }
    for (let i = 0; i < n; i++) out[i] /= total;
    return { power: out, binHz: ok[0].binHz, used: total };
  }

  function logGrid(f0, f1, perOctave) {
    const out = [], n = Math.round(Math.log2(f1 / f0) * perOctave);
    for (let i = 0; i <= n; i++) out.push(f0 * Math.pow(2, i / perOctave));
    return out;
  }

  /* Fractional-octave smoothing of a power spectrum onto grid, in dB. */
  function smoothDb(power, binHz, grid, fraction) {
    return grid.map(f => {
      const lo = f * Math.pow(2, -0.5 / fraction), hi = f * Math.pow(2, 0.5 / fraction);
      let a = Math.max(1, Math.ceil(lo / binHz)), b = Math.min(power.length - 1, Math.floor(hi / binHz));
      if (b < a) a = b = Math.min(power.length - 1, Math.max(1, Math.round(f / binHz)));
      let s = 0;
      for (let i = a; i <= b; i++) s += power[i];
      return 10 * Math.log10(s / (b - a + 1) + 1e-30);
    });
  }

  /* RBJ biquad magnitude in dB at f for the given design, at rate sr. */
  function biquadDb(shape, fc, q, gainDb, f, sr) {
    const A = Math.pow(10, gainDb / 40), w = 2 * Math.PI * fc / sr, cw = Math.cos(w), al = Math.sin(w) / (2 * q);
    let b0, b1, b2, a0, a1, a2;
    if (shape === 'peak') { b0 = 1 + al * A; b1 = -2 * cw; b2 = 1 - al * A; a0 = 1 + al / A; a1 = -2 * cw; a2 = 1 - al / A; }
    else if (shape === 'hp') { b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = (1 + cw) / 2; a0 = 1 + al; a1 = -2 * cw; a2 = 1 - al; }
    else {
      const sq = 2 * Math.sqrt(A) * al, s = shape === 'low' ? 1 : -1;
      b0 = A * ((A + 1) - s * (A - 1) * cw + sq); b1 = s * 2 * A * ((A - 1) - s * (A + 1) * cw); b2 = A * ((A + 1) - s * (A - 1) * cw - sq);
      a0 = (A + 1) + s * (A - 1) * cw + sq; a1 = -s * 2 * ((A - 1) + s * (A + 1) * cw); a2 = (A + 1) + s * (A - 1) * cw - sq;
    }
    const W = 2 * Math.PI * f / sr, c1 = Math.cos(W), s1 = Math.sin(W), c2 = Math.cos(2 * W), s2 = Math.sin(2 * W);
    const nr = b0 + b1 * c1 + b2 * c2, ni = -(b1 * s1 + b2 * s2), dr = a0 + a1 * c1 + a2 * c2, di = -(a1 * s1 + a2 * s2);
    return 10 * Math.log10((nr * nr + ni * ni) / (dr * dr + di * di));
  }

  /* Response of room filters ({frequency,q,gain_db}) as the engine runs them. */
  function filtersDb(filters, grid) {
    return grid.map(f => filters.reduce((s, x) => s + (x.gain_db ? biquadDb('peak', x.frequency, x.q, x.gain_db, f, ENGINE_RATE) : 0), 0));
  }

  /* The owner four-band equaliser (owner_eq.h / speaker_dsp.h bands). */
  function ownerEqDb(eq, grid) {
    if (!eq) return grid.map(() => 0);
    const bands = [['low', 120, 0.707, eq.bass], ['peak', 400, 0.9, eq.low_mid], ['peak', 2500, 0.9, eq.high_mid], ['high', 6000, 0.707, eq.treble]];
    return grid.map(f => bands.reduce((s, b) => s + (b[3] ? biquadDb(b[0], b[1], b[2], b[3], f, ENGINE_RATE) : 0), 0));
  }

  /*
   * The speaker's own voicing in the audio engine (LibreEcho-Platform
   * speaker_dsp.h / biscuit_speaker_dsp.h): a deliberate bass lift that grows
   * as the volume falls. It is part of what the phone hears but is not the
   * room, so it is taken out before fitting, like the owner equaliser;
   * otherwise the fit reads the designed bass as room boom and cuts it.
   * `volume` is the level the sweep played at (the reply volume when one is
   * set, since the sweep is a reply-class sound).
   */
  const VOICING = {
    radar: {
      steps: [50, 60, 70, 80, 100],
      loudness: [['low', 140, 1.9], ['peak', 60, 0.6], ['peak', 1770, 3.6], ['high', 2550, 3.9], ['peak', 3000, 0.3]],
      gains: [[7.4, 7.1, -0.9, 3.4, 1.1], [6.5, 5.5, -0.9, 3.4, 1.1], [5.6, 4.6, -1.9, 2.9, 1.3], [4.9, 3.4, -2.5, 2.3, 1.2], [3.2, 1.5, -2.5, 2.3, 1.2]],
      fixed: [['low', 177, 0.72, 4.8], ['peak', 81, 0.85, 2.0]]
    },
    biscuit: {
      fixed: [['hp', 34.6, 0.508, 0], ['low', 434.4, 1.459, 7.82], ['peak', 65.1, 8, -30], ['peak', 189.4, 2.236, 5.36], ['peak', 126.8, 0.531, 19.93],
        ['peak', 369, 4.694, -2.12], ['peak', 1391.6, 0.569, 7.94], ['peak', 2757, 0.441, -24.68], ['peak', 4970.8, 2.154, 8.16], ['peak', 6490.3, 1.434, -29.7],
        ['peak', 8002.2, 0.377, 30], ['peak', 12532.5, 3.177, -13.84], ['peak', 6985.8, 8, 5.89], ['peak', 65, 8, -2.77], ['peak', 17117.7, 3.845, -9.84], ['peak', 59.3, 1.115, -3.45]]
    }
  };

  function voicingDb(profile, volume, grid) {
    const v = VOICING[profile] || (profile === undefined || profile === null ? VOICING.radar : null);
    if (!v) return grid.map(() => 0);
    const sections = v.fixed.slice();
    /* Unknown volume: assume the lowest step (volume 50 or below), where
       people listen most and the lift is largest. */
    const vol = typeof volume === 'number' && volume >= 0 ? volume : 50;
    if (v.loudness && vol > 0) {
      let i = 0;
      while (i < v.steps.length - 1 && vol > v.steps[i]) i++;
      v.loudness.forEach((s, k) => sections.push([s[0], s[1], s[2], v.gains[i][k]]));
    }
    return grid.map(f => sections.reduce((s, b) => s + (b[0] === 'hp' || b[3] ? biquadDb(b[0], b[1], b[2], b[3], f, ENGINE_RATE) : 0), 0));
  }

  /* Moving average in the log-frequency domain over +-halfOct octaves. */
  function smoothLog(values, grid, halfOct) {
    return values.map((_, i) => {
      let s = 0, n = 0;
      for (let j = 0; j < values.length; j++) if (Math.abs(Math.log2(grid[j] / grid[i])) <= halfOct) { s += values[j]; n++; }
      return s / n;
    });
  }

  /* Local linear regression in log frequency (triangular weights over
     +-halfOct): unlike a moving average it follows a speaker's roll-off
     slope instead of rounding it off into a false "peak" at the knee. */
  function localLinear(values, grid, halfOct) {
    const lx = grid.map(f => Math.log2(f));
    return values.map((_, i) => {
      let sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
      for (let j = 0; j < values.length; j++) {
        const d = lx[j] - lx[i], w = 1 - Math.abs(d) / halfOct;
        if (w <= 0) continue;
        sw += w; sx += w * d; sy += w * values[j]; sxx += w * d * d; sxy += w * d * values[j];
      }
      const det = sw * sxx - sx * sx;
      return Math.abs(det) < 1e-12 ? sy / sw : (sy * sxx - sx * sxy) / det;
    });
  }

  /* The room's own trend: a smooth curve through the response with peaks
     clipped away, so room modes do not pull it up while the speaker's
     roll-off and a phone microphone's tilt stay in it. */
  function trend(measDb, grid) {
    let t = measDb.slice(), s = t;
    for (let k = 0; k < 4; k++) { s = localLinear(t, grid, 0.75); t = measDb.map((v, i) => Math.min(v, s[i] + 0.5)); }
    return localLinear(t, grid, 0.5);
  }

  /*
   * Fit up to maxFilters peaking filters to bring measDb (on grid) down to its
   * trend inside [fLo, fHi]. Returns { filters, target, corrected } with the
   * filters rounded to the device's steps.
   */
  function fit(grid, measDb, opts) {
    /* Only real booms: a peak must stand 2 dB over the room's trend, no filter
       cuts more than 6 dB, all of them together never more than 6 dB at any
       frequency, nothing narrower than Q 6 (phone-recording wiggles), and
       nothing above 300 Hz, where cuts take away warmth and presence. */
    const o = Object.assign({ fLo: 35, fHi: 300, maxFilters: 5, threshold: 2, maxCut: 6, maxTotalCut: 6, qMax: 6, allowBoost: false, maxBoost: 3 }, opts || {});
    const target = trend(measDb, grid), err = measDb.map((v, i) => v - target[i]);
    const band = grid.map(f => f >= o.fLo && f <= o.fHi);
    const filters = [];
    const residual = () => { const h = filtersDb(filters, grid); return err.map((e, i) => e + h[i]); };
    const over = () => { const h = filtersDb(filters, grid); return h.reduce((s, v) => s + (v < -o.maxTotalCut ? 50 * (v + o.maxTotalCut) * (v + o.maxTotalCut) : 0), 0); };
    const cost = () => over() + residual().reduce((s, r, i) => s + (band[i] ? (r < 0 ? 2 * r * r : r * r) : 0.25 * r * r * (Math.abs(r) > 0.5 ? 1 : 0)), 0);
    const clamp = (x, lo, hi) => Math.min(hi, Math.max(lo, x));
    const limits = x => ({ fLo: o.fLo, fHi: o.fHi, qLo: x.gain_db > 0 ? 0.5 : 0.7, qHi: x.gain_db > 0 ? 2 : o.qMax, gLo: -o.maxCut, gHi: x.gain_db > 0 ? o.maxBoost : 0 });
    function refine(rounds) {
      for (let r = 0; r < rounds; r++) {
        for (const x of filters) {
          const L = limits(x);
          for (const [key, steps] of [['frequency', [1.02, 1 / 1.02]], ['q', [1.15, 1 / 1.15]], ['gain_db', [0.25, -0.25]]]) {
            let best = cost();
            for (const st of steps) {
              const old = x[key];
              x[key] = key === 'gain_db' ? clamp(old + st, L.gLo, L.gHi) : key === 'q' ? clamp(old * st, L.qLo, L.qHi) : clamp(old * st, L.fLo, L.fHi);
              const c = cost();
              if (c < best - 1e-9) best = c; else x[key] = old;
            }
          }
        }
      }
    }
    while (filters.length < o.maxFilters) {
      const r = residual();
      let at = -1, peak = 0;
      for (let i = 0; i < grid.length; i++) {
        if (!band[i]) continue;
        if (r[i] > peak) { peak = r[i]; at = i; }
        if (o.allowBoost && -r[i] > peak) {
          /* Only wide dips (at least a third of an octave below -2 dB). */
          let lo = i, hi = i;
          while (lo > 0 && r[lo - 1] < -2) lo--;
          while (hi < grid.length - 1 && r[hi + 1] < -2) hi++;
          if (Math.log2(grid[hi] / grid[lo]) >= 1 / 3) { peak = -r[i]; at = i; }
        }
      }
      if (at < 0 || peak < o.threshold) break;
      const sign = r[at] > 0 ? 1 : -1, halfVal = sign * peak / 2;
      let lo = at, hi = at;
      while (lo > 0 && sign * r[lo - 1] > sign * halfVal) lo--;
      while (hi < grid.length - 1 && sign * r[hi + 1] > sign * halfVal) hi++;
      const bw = Math.max(grid[hi] - grid[lo], grid[at] * 0.05);
      const x = { frequency: grid[at], q: grid[at] / bw, gain_db: sign > 0 ? -Math.min(peak, o.maxCut) : Math.min(peak, o.maxBoost) };
      const L = limits(x);
      x.q = clamp(x.q, L.qLo, L.qHi);
      filters.push(x);
      refine(3);
    }
    refine(6);
    /* The cost only discourages a summed cut past maxTotalCut; scale the cuts
       down until it holds exactly. */
    for (let k = 0; k < 8; k++) {
      const deepest = Math.min(0, ...filtersDb(filters, grid));
      if (deepest >= -o.maxTotalCut) break;
      const f = (o.maxTotalCut - 0.05) / -deepest;
      filters.forEach(x => { if (x.gain_db < 0) x.gain_db *= f; });
    }
    const kept = filters.filter(x => Math.abs(x.gain_db) >= 0.5).map(x => ({
      frequency: Math.round(x.frequency * 10) / 10, q: Math.round(x.q * 100) / 100, gain_db: Math.round(x.gain_db * 10) / 10
    })).sort((a, b) => a.frequency - b.frequency);
    const h = filtersDb(kept, grid);
    return { filters: kept, target, corrected: measDb.map((v, i) => v + h[i]) };
  }

  /* Scale a fit's cuts (and any boosts) by strength 0..1 for the slider. */
  function scaleFilters(filters, strength) {
    const s = Math.max(0, Math.min(1, strength));
    return filters.map(x => ({ frequency: x.frequency, q: x.q, gain_db: Math.round(x.gain_db * s * 10) / 10 })).filter(x => Math.abs(x.gain_db) >= 0.5);
  }

  /*
   * Which Echo is this? Every Echo plays its own comb of tones at once
   * (src/room_eq.h LE_ROOM_IDENT_*, GET /api/v1/audio/room "ident"); the
   * phone scores each comb against the noise floor between the tones.
   */
  const IDENT = { tones: 8, slots_max: 8, low_hz: 1000, span_hz: 3000, tone_ms: 1500, fade_ms: 50, level_dbfs: -18 };

  function identHz(slot, slots, tone, p) {
    const q = p || IDENT, all = q.tones * slots;
    return q.low_hz + Math.floor((q.span_hz * (tone * slots + slot) + Math.floor(all / 2)) / all);
  }

  /* Returns one entry per slot, { slot, db } (comb level above the noise
     floor, dB), loudest first. */
  function identScores(rec, sr, slots, p) {
    const q = p || IDENT, n = nextPow2(rec.length), re = new Float64Array(n), im = new Float64Array(n);
    for (let i = 0; i < rec.length; i++) re[i] = rec[i] * (0.5 - 0.5 * Math.cos(2 * Math.PI * i / (rec.length - 1)));
    fft(re, im, false);
    const binHz = sr / n, pw = k => re[k] * re[k] + im[k] * im[k];
    const near = Math.max(1, Math.round(3 / binHz)), guard = Math.max(2, Math.round(12 / binHz));
    const tones = [];
    for (let s = 0; s < slots; s++) for (let t = 0; t < q.tones; t++) tones.push(identHz(s, slots, t, q) / binHz);
    const lo = Math.floor((q.low_hz - 60) / binHz), hi = Math.min(n / 2 - 1, Math.ceil((q.low_hz + q.span_hz + 60) / binHz)), floor = [];
    for (let k = lo; k <= hi; k++) if (!tones.some(c => Math.abs(k - c) <= guard)) floor.push(pw(k));
    floor.sort((x, y) => x - y);
    const noise = (floor.length ? floor[floor.length >> 1] : 0) + 1e-30;
    const out = [];
    for (let s = 0; s < slots; s++) {
      let sum = 0;
      for (let t = 0; t < q.tones; t++) {
        const c = Math.round(identHz(s, slots, t, q) / binHz);
        let best = 0;
        for (let k = c - near; k <= c + near; k++) best = Math.max(best, pw(k));
        sum += best;
      }
      out.push({ slot: s, db: 10 * Math.log10(sum / q.tones / noise) });
    }
    return out.sort((x, y) => y.db - x.db);
  }

  const api = { fft, nextPow2, sweepSignal, deconvolve, analyseRecording, combine, logGrid, smoothDb, biquadDb, filtersDb, ownerEqDb, voicingDb, VOICING, scaleFilters, trend, fit, identHz, identScores, IDENT, ENGINE_RATE };
  if (typeof module === 'object' && module.exports) module.exports = api;
  else root.RoomEqDsp = api;
})(typeof self !== 'undefined' ? self : this);
