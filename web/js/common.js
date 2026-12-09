/* Ballast web UI shared helpers: reconnecting WebSocket, ring buffers, canvas plotting. */
(function (global) {
  'use strict';
  const BL = {};

  /* ---------------------------------------------------------------- WebSocket */
  /**
   * Connect to ws(s)://<location.host><path> and keep reconnecting with backoff.
   * handlers: { onopen(), onmessage(obj), onclose(), onstatus('connecting'|'open'|'closed') }
   * opts.staleMs: if no message arrives for this long, drop and reconnect.
   */
  BL.connect = function (path, handlers, opts) {
    opts = opts || {};
    const url = (location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + path;
    let ws = null, timer = null, watchdog = null, delay = 400, stopped = false, lastMsg = 0;
    const ctl = {
      send(obj) {
        if (ws && ws.readyState === 1) { ws.send(typeof obj === 'string' ? obj : JSON.stringify(obj)); return true; }
        return false;
      },
      isOpen() { return !!ws && ws.readyState === 1; },
      close() { stopped = true; clearTimeout(timer); clearInterval(watchdog); if (ws) ws.close(); },
    };
    function status(s) { if (handlers.onstatus) handlers.onstatus(s); }
    function open() {
      status('connecting');
      try { ws = new WebSocket(url); } catch (e) { retry(); return; }
      const mine = ws;
      mine.onopen = function () {
        delay = 400; lastMsg = performance.now(); status('open');
        if (handlers.onopen) handlers.onopen();
      };
      mine.onmessage = function (ev) {
        lastMsg = performance.now();
        let m; try { m = JSON.parse(ev.data); } catch (e) { return; }
        if (m && handlers.onmessage) handlers.onmessage(m);
      };
      mine.onclose = function () {
        if (mine !== ws) return;
        status('closed');
        if (handlers.onclose) handlers.onclose();
        retry();
      };
      mine.onerror = function () { try { mine.close(); } catch (e) { /* ignore */ } };
    }
    function retry() {
      if (stopped) return;
      clearTimeout(timer);
      timer = setTimeout(open, delay);
      delay = Math.min(delay * 1.6, 4000);
    }
    if (opts.staleMs) {
      watchdog = setInterval(function () {
        if (ws && ws.readyState === 1 && performance.now() - lastMsg > opts.staleMs) { try { ws.close(); } catch (e) { /* ignore */ } }
      }, 1000);
    }
    open();
    return ctl;
  };

  /* ------------------------------------------------------------- time series */
  /** Fixed-capacity time series: timestamps (performance.now ms) + nch value channels. */
  BL.TimeSeries = function (cap, nch) {
    this.cap = cap; this.n = 0; this.head = 0;
    this.t = new Float64Array(cap);
    this.v = [];
    for (let i = 0; i < nch; i++) this.v.push(new Float32Array(cap));
  };
  BL.TimeSeries.prototype.push = function (t /*, ...vals */) {
    const i = this.head;
    this.t[i] = t;
    for (let c = 0; c < this.v.length; c++) this.v[c][i] = arguments[c + 1];
    this.head = (i + 1) % this.cap;
    if (this.n < this.cap) this.n++;
  };
  /** index of the k-th oldest sample (0 = oldest) */
  BL.TimeSeries.prototype.idx = function (k) { return (this.head - this.n + k + this.cap * 2) % this.cap; };

  /* ----------------------------------------------------------------- canvas */
  /** Size the backing store to the on-screen size (handles CSS transform scaling + DPR). */
  BL.fit = function (canvas) {
    const r = canvas.getBoundingClientRect();
    const dpr = global.devicePixelRatio || 1;
    const bw = Math.max(1, Math.round(r.width * dpr)), bh = Math.max(1, Math.round(r.height * dpr));
    if (canvas.width !== bw || canvas.height !== bh) { canvas.width = bw; canvas.height = bh; }
    const lw = canvas.clientWidth || r.width, lh = canvas.clientHeight || r.height;
    const ctx = canvas.getContext('2d');
    ctx.setTransform(bw / lw, 0, 0, bh / lh, 0, 0);
    return { ctx: ctx, w: lw, h: lh };
  };

  /** Round a range outward to "nice" tick values. Returns {lo, hi, step}. */
  BL.niceRange = function (lo, hi, targetTicks) {
    if (hi - lo < 1e-9) { hi = lo + 1; }
    const raw = (hi - lo) / (targetTicks || 4);
    const p = Math.pow(10, Math.floor(Math.log10(raw)));
    const f = raw / p;
    const step = (f <= 1 ? 1 : f <= 2 ? 2 : f <= 5 ? 5 : 10) * p;
    return { lo: Math.floor(lo / step) * step, hi: Math.ceil(hi / step) * step, step: step };
  };

  /**
   * Plot one channel of a TimeSeries as a scrolling trace.
   * box {x,y,w,h}; view {now (ms), span (s), ymin, ymax}; style {color, width, fill, limits:{lo,hi,color}}
   */
  BL.trace = function (ctx, ts, ch, box, view, style) {
    const n = ts.n; if (n < 2) return;
    const arr = ts.v[ch], spanMs = view.span * 1000;
    const ys = box.h / (view.ymax - view.ymin);
    const px = function (t) { return box.x + box.w * (1 - (view.now - t) / spanMs); };
    const py = function (v) { return box.y + box.h - (v - view.ymin) * ys; };
    function path() {
      ctx.beginPath();
      let started = false;
      for (let k = 0; k < n; k++) {
        const i = ts.idx(k), t = ts.t[i];
        if (view.now - t > spanMs + 500) continue;
        const x = px(t), y = Math.max(box.y - 4, Math.min(box.y + box.h + 4, py(arr[i])));
        if (!started) { ctx.moveTo(x, y); started = true; } else ctx.lineTo(x, y);
      }
    }
    ctx.save();
    ctx.beginPath(); ctx.rect(box.x, box.y - 2, box.w, box.h + 4); ctx.clip();
    if (style.fill) {
      path();
      const last = ts.idx(n - 1);
      ctx.lineTo(px(ts.t[last]), py(style.fillTo !== undefined ? style.fillTo : view.ymin));
      const first = ts.idx(0);
      ctx.lineTo(px(ts.t[first]), py(style.fillTo !== undefined ? style.fillTo : view.ymin));
      ctx.closePath(); ctx.fillStyle = style.fill; ctx.fill();
    }
    path();
    ctx.strokeStyle = style.color; ctx.lineWidth = style.width || 2; ctx.lineJoin = 'round'; ctx.stroke();
    if (style.limits) {      // redraw the out-of-limit parts in the alarm color
      const L = style.limits;
      ctx.save();
      ctx.beginPath();
      ctx.rect(box.x, box.y - 4, box.w, Math.max(0, py(L.hi) - box.y + 4));
      ctx.rect(box.x, py(L.lo), box.w, box.y + box.h + 4 - py(L.lo));
      ctx.clip();
      path(); ctx.strokeStyle = L.color; ctx.lineWidth = (style.width || 2) + 0.5; ctx.stroke();
      ctx.restore();
    }
    ctx.restore();
  };

  BL.fmt = {
    int: function (n) { return Math.round(n).toLocaleString('en-US'); },
    fix: function (n, d) { return Number(n).toFixed(d); },
    hms: function (d) {
      const p = function (x) { return (x < 10 ? '0' : '') + x; };
      return p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds());
    },
  };

  /** Set textContent only when it changed (avoids needless layout/paint). */
  BL.setText = function (el, s) { if (el._t !== s) { el._t = s; el.textContent = s; } };
  BL.setHTML = function (el, s) { if (el._h !== s) { el._h = s; el.innerHTML = s; } };
  BL.setClass = function (el, c) { if (el._c !== c) { el._c = c; el.className = c; } };

  global.BL = BL;
})(window);
