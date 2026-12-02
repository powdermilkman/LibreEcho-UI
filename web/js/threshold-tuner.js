/*
 * Threshold tuner: one card per detector with a chart of its recent
 * confidence scores, a vertical slider beside it that sets the threshold,
 * and a play button under each peak to hear what was heard.
 *
 * Self-contained so that other pages (and the Home Assistant panel) can
 * reuse it: it knows nothing about app.js. The host passes how to load the
 * traces, save a threshold, fetch a clip and clear the audio:
 *
 *   LibreEchoTuner.mount(element, {
 *     load: () => Promise<{available, watching, now_ms, detectors:[trace]}>,
 *     save: (name, threshold) => Promise<{threshold}>,
 *     clip: id => Promise<Blob>,
 *     clear: () => Promise,
 *     keep: (id, kind) => Promise,  // optional: file a clip into the wake
 *                                   // training clips ('wake' or 'near')
 *     active: () => boolean,      // false stops polling (page left)
 *     notify: (text, isError) => void,
 *     interval: 1000
 *   })
 *
 * A trace is what the device's detector reports (src/adapter/tuner_trace.h):
 * name, label, now_ms, bucket_ms, scores (thousandths, -1 = not listening,
 * oldest first), floor, threshold, default, min, max, step and peaks
 * [{t_ms, score, threshold, fired, clip}].
 */
(function () {
  'use strict';

  var SVG = 'http://www.w3.org/2000/svg';
  var W = 1000, H = 260;
  var KIND = { wake: 'Wake word', wake2: 'Second wake word', stop: 'Stop word' };

  function el(tag, cls, text) {
    var node = document.createElement(tag);
    if (cls) node.className = cls;
    if (text !== undefined) node.textContent = text;
    return node;
  }
  function svg(tag, attrs) {
    var node = document.createElementNS(SVG, tag), key;
    for (key in attrs) node.setAttribute(key, attrs[key]);
    return node;
  }
  function fmt(v) { return (Math.round(v * 1000) / 1000).toFixed(3); }
  function ago(ms) {
    var s = Math.max(0, Math.round(ms / 1000));
    return s < 60 ? s + ' s ago' : Math.floor(s / 60) + ' min ' + (s % 60) + ' s ago';
  }
  function clamp(v, lo, hi) { return v < lo ? lo : v > hi ? hi : v; }

  function Card(host, trace) {
    var self = this;
    this.host = host;
    this.name = trace.name;
    this.pending = null;
    this.pendingUntil = 0;
    this.dragging = false;
    this.root = el('article', 'tuner-card');

    var head = el('div', 'tuner-head');
    var title = el('h3');
    this.titleText = el('span');
    this.kind = el('small', 'tuner-kind');
    title.appendChild(this.titleText);
    title.appendChild(this.kind);
    this.value = el('span', 'tuner-value');
    head.appendChild(title);
    head.appendChild(this.value);
    this.root.appendChild(head);

    var body = el('div', 'tuner-body');
    var plot = el('div', 'tuner-plot');
    this.chart = svg('svg', { viewBox: '0 0 ' + W + ' ' + H, preserveAspectRatio: 'none', 'class': 'tuner-chart', role: 'img' });
    this.grid = svg('g', { 'class': 'tuner-grid' });
    [0.25, 0.5, 0.75].forEach(function (v) {
      self.grid.appendChild(svg('line', { x1: 0, x2: W, y1: H * (1 - v), y2: H * (1 - v), 'vector-effect': 'non-scaling-stroke' }));
    });
    this.band = svg('rect', { x: 0, width: W, 'class': 'tuner-band' });
    this.trace = svg('path', { 'class': 'tuner-trace', 'vector-effect': 'non-scaling-stroke', fill: 'none' });
    this.peaks = svg('g', { 'class': 'tuner-peaks' });
    this.line = svg('line', { x1: 0, x2: W, 'class': 'tuner-threshold', 'vector-effect': 'non-scaling-stroke' });
    this.chart.appendChild(this.grid);
    this.chart.appendChild(this.band);
    this.chart.appendChild(this.trace);
    this.chart.appendChild(this.peaks);
    this.chart.appendChild(this.line);
    plot.appendChild(this.chart);
    this.plays = el('div', 'tuner-plays');
    plot.appendChild(this.plays);
    var axis = el('div', 'tuner-axis');
    axis.appendChild(el('span', '', '2 min ago'));
    axis.appendChild(el('span', '', '1 min'));
    axis.appendChild(el('span', '', 'now'));
    plot.appendChild(axis);
    body.appendChild(plot);

    /* The slider shares the chart's vertical scale: its track spans the
     * reachable range, placed at the same height in the column. */
    var column = el('div', 'tuner-column');
    this.column = column;
    this.track = el('div', 'tuner-track');
    this.handle = el('div', 'tuner-handle');
    this.handle.tabIndex = 0;
    this.handle.setAttribute('role', 'slider');
    this.handle.setAttribute('aria-orientation', 'vertical');
    column.appendChild(this.track);
    column.appendChild(this.handle);
    body.appendChild(column);
    this.root.appendChild(body);

    this.summary = el('p', 'tuner-summary muted');
    this.root.appendChild(this.summary);
    var row = el('div', 'button-row tuner-actions');
    this.reset = el('button', 'secondary-btn', 'Reset to default');
    this.reset.type = 'button';
    row.appendChild(this.reset);
    /* Wake word cards can keep the peak last played for wake word training,
     * filed with the near misses and real wakes where it is labelled. */
    this.keepButton = null;
    this.lastPlayed = null;
    if (host.options.keep && /^wake/.test(trace.name)) {
      this.keepButton = el('button', 'secondary-btn', 'Keep last played for training');
      this.keepButton.type = 'button';
      this.keepButton.disabled = true;
      this.keepButton.title = 'Play a peak first';
      row.appendChild(this.keepButton);
      this.keepButton.onclick = function () {
        var clip = self.lastPlayed;
        if (!clip) return;
        self.keepButton.disabled = true;
        host.options.keep(clip.id, clip.fired ? 'wake' : 'near').then(function () {
          host.notify('Kept. Label it under Wake word training clips on the Privacy page.');
          self.keepButton.title = 'Kept';
        }).catch(function (error) {
          self.keepButton.disabled = false;
          host.notify(error && error.message ? error.message : 'Clip could not be kept', true);
        });
      };
    }
    this.root.appendChild(row);

    this.reset.onclick = function () { if (self.data) self.commit(self.data['default']); };
    column.addEventListener('pointerdown', function (event) {
      if (!self.data || !self.data.control) return;
      self.dragging = true;
      column.setPointerCapture(event.pointerId);
      self.preview(self.fromY(event.clientY));
      event.preventDefault();
    });
    column.addEventListener('pointermove', function (event) {
      if (self.dragging) self.preview(self.fromY(event.clientY));
    });
    function release(event) {
      if (!self.dragging) return;
      self.dragging = false;
      try { column.releasePointerCapture(event.pointerId); } catch (e) { /* already released */ }
      self.commit(self.shown);
    }
    column.addEventListener('pointerup', release);
    column.addEventListener('pointercancel', release);
    this.handle.addEventListener('keydown', function (event) {
      var d = self.data, step, next;
      if (!d || !d.control) return;
      step = event.shiftKey ? d.step * 10 : d.step;
      if (event.key === 'ArrowUp' || event.key === 'ArrowRight') next = self.shown + step;
      else if (event.key === 'ArrowDown' || event.key === 'ArrowLeft') next = self.shown - step;
      else if (event.key === 'Home') next = d.min;
      else if (event.key === 'End') next = d.max;
      else return;
      event.preventDefault();
      self.preview(next);
      clearTimeout(self.keyTimer);
      self.keyTimer = setTimeout(function () { self.commit(self.shown); }, 600);
    });
  }

  Card.prototype.fromY = function (clientY) {
    var box = this.chart.getBoundingClientRect();
    return 1 - clamp((clientY - box.top) / box.height, 0, 1);
  };

  Card.prototype.snap = function (v) {
    var d = this.data;
    v = clamp(v, d.min, d.max);
    return clamp(d['default'] + Math.round((v - d['default']) / d.step) * d.step, d.min, d.max);
  };

  Card.prototype.preview = function (v) {
    this.shown = this.snap(v);
    this.drawThreshold();
  };

  Card.prototype.commit = function (v) {
    var self = this, value = this.snap(v);
    this.pending = value;
    this.pendingUntil = Date.now() + 4000;
    this.shown = value;
    this.drawThreshold();
    this.host.options.save(this.name, value).then(function (out) {
      var applied = out && typeof out.threshold === 'number' ? out.threshold : value;
      self.pending = applied;
      self.pendingUntil = Date.now() + 4000;
      self.shown = applied;
      self.drawThreshold();
      self.host.notify('Threshold set to ' + fmt(applied));
    }).catch(function (error) {
      self.pending = null;
      self.host.notify(error && error.message ? error.message : 'Threshold could not be saved', true);
      self.update(self.data, self.serverNow);
    });
  };

  Card.prototype.y = function (v) { return H * (1 - clamp(v, 0, 1)); };

  /* Threshold line, slider and the peak colours follow the shown value. */
  Card.prototype.drawThreshold = function () {
    var d = this.data, v = this.shown, y = this.y(v), self = this, above = 0, total = 0;
    var topPct, heightPct;
    this.line.setAttribute('y1', y);
    this.line.setAttribute('y2', y);
    this.band.setAttribute('y', 0);
    this.band.setAttribute('height', y);
    topPct = (1 - d.max) * 100;
    heightPct = (d.max - d.min) * 100;
    this.track.style.top = topPct + '%';
    this.track.style.height = heightPct + '%';
    this.handle.style.top = (1 - v) * 100 + '%';
    this.handle.setAttribute('aria-valuemin', fmt(d.min));
    this.handle.setAttribute('aria-valuemax', fmt(d.max));
    this.handle.setAttribute('aria-valuenow', fmt(v));
    this.handle.setAttribute('aria-label', (d.label || d.name) + ' threshold');
    this.handle.setAttribute('aria-valuetext', 'threshold ' + fmt(v));
    this.value.textContent = 'Threshold ' + fmt(v) + (Math.abs(v - d['default']) < d.step / 2 ? ' (default)' : '');
    this.reset.disabled = !d.control || Math.abs(v - d['default']) < d.step / 2;
    this.root.classList.toggle('tuner-locked', !d.control);
    (this.peakMarks || []).forEach(function (mark) {
      var on = mark.peak.score >= v;
      mark.node.classList.toggle('tuner-over', on);
      if (mark.button) mark.button.classList.toggle('tuner-over', on);
    });
    (d.peaks || []).forEach(function (p) { total++; if (p.score >= v) above++; });
    this.summary.textContent = total
      ? 'At ' + fmt(v) + ', ' + above + ' of the last ' + total + (total === 1 ? ' peak' : ' peaks') +
        ' would ' + (self.name === 'stop' ? 'count as "stop"' : 'wake the device') +
        '. Peaks in colour reach the threshold; a filled dot marks one that did at the time.'
      : 'No peaks yet. Say the word a few times, and some near misses, then drag the slider between them.';
  };

  Card.prototype.update = function (d, serverNow) {
    var self = this, window, offset, points = [], i, x, value, pen = false, path = '';
    this.data = d;
    this.serverNow = serverNow;
    this.titleText.textContent = d.label || d.name;
    this.kind.textContent = KIND[d.name] || d.name;
    if (this.pending !== null && Date.now() < this.pendingUntil && Math.abs(d.threshold - this.pending) > d.step / 2) {
      /* The device has not reported the new threshold yet. */
    } else {
      this.pending = null;
    }
    if (!this.dragging) this.shown = this.pending !== null ? this.pending : d.threshold;

    window = d.bucket_ms * d.scores.length;
    offset = Math.max(0, serverNow - d.now_ms);
    for (i = 0; i < d.scores.length; i++) {
      value = d.scores[i];
      x = W * (1 - ((d.scores.length - 1 - i) * d.bucket_ms + offset) / window);
      if (value < 0 || x < 0) { pen = false; continue; }
      path += (pen ? 'L' : 'M') + x.toFixed(1) + ' ' + this.y(value / 1000).toFixed(1);
      pen = true;
    }
    this.trace.setAttribute('d', path);

    /* Peaks keep their nodes between polls (keyed by time), so a click on a
     * play button is never lost to a redraw. */
    var marks = this.marks || (this.marks = {}), keep = {};
    var minGap = 30 / Math.max(1, this.plays.clientWidth || 600) * 100;
    var lastRight = [-100, -100, -100, -100], rows = 1;
    this.peakMarks = [];
    (d.peaks || []).forEach(function (p) {
      var age = serverNow - p.t_ms, px = W * (1 - age / window), key = String(p.t_ms), mark = marks[key], row, pct, title;
      if (px < 0 || px > W) return;
      keep[key] = true;
      if (!mark) {
        mark = marks[key] = { group: svg('g', {}), stem: svg('line', { 'vector-effect': 'non-scaling-stroke' }),
          dot: svg('circle', { r: 5, 'vector-effect': 'non-scaling-stroke' }), button: el('button', 'tuner-play', '▶') };
        mark.group.appendChild(mark.stem);
        mark.group.appendChild(mark.dot);
        self.peaks.appendChild(mark.group);
        mark.button.type = 'button';
        mark.button.onclick = function () {
          if (!mark.clip) return;
          self.host.play(mark.clip, mark.button);
          if (self.keepButton) {
            self.lastPlayed = { id: mark.clip, fired: mark.fired };
            self.keepButton.disabled = false;
            self.keepButton.title = 'Keep the peak you just played';
          }
        };
        self.plays.appendChild(mark.button);
      }
      mark.clip = p.clip;
      mark.fired = !!p.fired;
      mark.group.setAttribute('class', 'tuner-peak' + (p.fired ? ' tuner-fired' : ''));
      mark.stem.setAttribute('x1', px); mark.stem.setAttribute('x2', px);
      mark.stem.setAttribute('y1', H); mark.stem.setAttribute('y2', self.y(p.score));
      mark.dot.setAttribute('cx', px); mark.dot.setAttribute('cy', self.y(p.score));
      title = p.clip ? 'Play what was heard: ' + fmt(p.score) + ', ' + ago(age)
        : 'No audio: audio is only kept while this page is open';
      mark.button.title = title;
      mark.button.setAttribute('aria-label', title);
      mark.button.disabled = !p.clip;
      /* Up to four rows so neighbouring peaks keep separate buttons. */
      pct = px / W * 100;
      for (row = 0; row < lastRight.length - 1 && pct < lastRight[row]; row++) {}
      lastRight[row] = pct + minGap;
      if (row + 1 > rows) rows = row + 1;
      mark.button.style.left = pct + '%';
      mark.button.style.top = 4 + row * 28 + 'px';
      self.peakMarks.push({ peak: p, node: mark.group, button: mark.button });
    });
    Object.keys(marks).forEach(function (key) {
      if (keep[key]) return;
      self.peaks.removeChild(marks[key].group);
      self.plays.removeChild(marks[key].button);
      delete marks[key];
    });
    this.plays.style.height = 8 + rows * 28 + 'px';
    this.chart.setAttribute('aria-label', (d.label || d.name) + ': ' + (d.peaks || []).length + ' recent peaks');
    this.drawThreshold();
  };

  function Tuner(element, options) {
    this.element = element;
    this.options = options;
    this.cards = {};
    this.audio = null;
    this.audioUrl = null;
    element.classList.add('tuner');
    element.textContent = '';
    this.status = el('p', 'muted tuner-status', 'Loading recent scores…');
    this.list = el('div', 'tuner-list');
    var foot = el('div', 'tuner-foot');
    foot.appendChild(el('p', 'muted tuner-privacy',
      'Scores are kept for two minutes. The audio of each peak is kept in memory only while this page is open, ' +
      'eight per detector, and is deleted a few minutes after you leave, when you clear it, or when the Echo restarts.'));
    this.clearButton = el('button', 'secondary-btn', 'Clear audio');
    this.clearButton.type = 'button';
    foot.appendChild(this.clearButton);
    element.appendChild(this.status);
    element.appendChild(this.list);
    element.appendChild(foot);
    var self = this;
    this.clearButton.onclick = function () {
      options.clear().then(function () { self.notify('Tuner audio cleared'); self.poll(); })
        .catch(function (error) { self.notify(error && error.message ? error.message : 'Could not clear', true); });
    };
    this.poll();
  }

  Tuner.prototype.notify = function (text, isError) {
    if (this.options.notify) this.options.notify(text, !!isError);
  };

  Tuner.prototype.play = function (id, button) {
    var self = this;
    if (this.audio) { this.audio.pause(); this.audio = null; }
    if (this.audioUrl) { URL.revokeObjectURL(this.audioUrl); this.audioUrl = null; }
    button.classList.add('tuner-playing');
    this.options.clip(id).then(function (blob) {
      self.audioUrl = URL.createObjectURL(blob);
      self.audio = new Audio(self.audioUrl);
      self.audio.onended = function () { button.classList.remove('tuner-playing'); };
      return self.audio.play();
    }).catch(function (error) {
      button.classList.remove('tuner-playing');
      self.notify(error && error.message ? error.message : 'Clip could not be played', true);
    });
  };

  Tuner.prototype.poll = function () {
    var self = this;
    clearTimeout(this.timer);
    if (this.options.active && !this.options.active()) return this.stop();
    if (document.hidden) { this.timer = setTimeout(function () { self.poll(); }, 2000); return; }
    this.options.load().then(function (data) { self.render(data); }).catch(function (error) {
      self.status.textContent = error && error.message ? error.message : 'Scores could not be loaded.';
      self.status.hidden = false;
    }).then(function () {
      if (!self.options.active || self.options.active())
        self.timer = setTimeout(function () { self.poll(); }, self.options.interval || 1000);
      else self.stop();
    });
  };

  Tuner.prototype.stop = function () {
    clearTimeout(this.timer);
    if (this.audio) this.audio.pause();
    if (this.audioUrl) URL.revokeObjectURL(this.audioUrl);
    this.audio = this.audioUrl = null;
  };

  Tuner.prototype.render = function (data) {
    var self = this, seen = {};
    if (!data || data.available === false) {
      this.status.textContent = 'The wake word service is not running, so there are no scores to show.';
      this.status.hidden = false;
      return;
    }
    var detectors = data.detectors || [];
    this.status.hidden = detectors.length > 0;
    if (!detectors.length) this.status.textContent = 'Waiting for the first scores from the device…';
    detectors.forEach(function (trace) {
      var card = self.cards[trace.name];
      if (!card) {
        card = self.cards[trace.name] = new Card(self, trace);
        self.list.appendChild(card.root);
      }
      seen[trace.name] = true;
      card.update(trace, typeof data.now_ms === 'number' ? data.now_ms : trace.now_ms);
    });
    Object.keys(this.cards).forEach(function (name) {
      if (!seen[name]) { self.list.removeChild(self.cards[name].root); delete self.cards[name]; }
    });
  };

  window.LibreEchoTuner = {
    mount: function (element, options) { return new Tuner(element, options); }
  };
})();
