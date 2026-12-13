/* Ballast operator console (iPad): controls, event list, COMTRADE (IEEE C37.111 ASCII) viewer. */
(function () {
  'use strict';
  const $ = function (id) { return document.getElementById(id); };
  const C = { cyan: '#3fb8ff', green: '#2fd27a', amber: '#ffb02e', red: '#ff4d5e', violet: '#a58bff', blue: '#5b9dff',
              dim: '#8798ab', faint: '#566478', grid: 'rgba(255,255,255,0.08)' };

  /* ================================================================= state */
  const S = { mode: null, pendingMode: null, pendingAt: 0, stress: false, virtualRacks: 5, virtualPendingAt: 0, phones: 0 };
  let acked = new Set();
  try { acked = new Set(JSON.parse(localStorage.getItem('bl_acked') || '[]')); } catch (e) { /* private mode */ }
  const events = [];            // {id, ts, kind, detail, at}
  let selected = null;          // event id
  let rec = null;               // parsed COMTRADE record
  let zoom = 'full';
  let cursorT = null;

  /* ============================================================ connection */
  const conn = BL.connect('/ws/ui', {
    onstatus: function (s) {
      BL.setClass($('conn'), 'conn ' + s);
      BL.setText($('conn'), s === 'open' ? 'LIVE' : s === 'connecting' ? 'CONNECTING' : 'OFFLINE');
      document.body.classList.toggle('down', s !== 'open');
      if (s === 'open') { loadEvents(); loadCommission(); }
    },
    onmessage: function (m) {
      if (m.t === 'telemetry') onTelemetry(m);
      else if (m.t === 'event') onEvent(m, true);
      else if (m.t === 'commission') onCommission(m);
      else if (m.t === 'replay' && m.status === 'done') showReplay(m);
    },
  }, { staleMs: 4000 });
  const send = function (o) { return conn.send(o); };

  function toast(msg) {
    const t = $('toast'); t.textContent = msg; t.classList.add('show');
    clearTimeout(toast._t); toast._t = setTimeout(function () { t.classList.remove('show'); }, 1800);
  }

  /* ========================================================== live status */
  function onTelemetry(m) {
    BL.setText($('hP').firstChild, BL.fmt.fix(m.p_mw, 1));
    BL.setText($('hV').firstChild, BL.fmt.fix(m.v_pu, 3));
    BL.setText($('hF').firstChild, BL.fmt.fix(m.f_hz, 3));
    $('hV').style.color = m.v_pu < 0.9 ? C.red : ''; $('hF').style.color = Math.abs(m.f_hz - 60) > 0.05 ? C.red : '';
    const mode = $('hMode'); BL.setClass(mode, 'badge ' + (m.mode === 'ACTIVE' ? 'ok' : 'bad')); BL.setText(mode.lastChild, m.mode);
    const rs = m.rt_state || 'NORMAL', rt = $('hRt');
    BL.setClass(rt, 'badge ' + (rs === 'NORMAL' ? 'ok' : rs === 'STAGGER' ? 'info' : 'warn')); BL.setText(rt.lastChild, rs);
    S.mode = m.mode;
    if (S.pendingMode && (m.mode === S.pendingMode || performance.now() - S.pendingAt > 1500)) S.pendingMode = null;
    renderMode();
    const racks = m.racks || [];
    S.phones = racks.filter(function (r) { return r.src === 'phone' && r.online; }).length;
    if (performance.now() - S.virtualPendingAt > 2000) {
      S.virtualRacks = racks.filter(function (r) { return r.src === 'virtual'; }).length;
      BL.setText($('oRacks'), String(S.virtualRacks));
    }
    BL.setText($('rackHint'), S.phones + ' phone rack' + (S.phones === 1 ? '' : 's') + ' connected · ' + racks.length + ' racks total (max 16)');
  }

  /* ============================================================ commissioning */
  const K = { running: false, phase: 0, phases: 6, total: 1, tLeft: 0, at: 0, lastMsg: 0, starting: -1e9 };
  const dots = $('clDots');
  for (let i = 0; i < 6; i++) dots.appendChild(document.createElement('i'));
  const lockables = Array.prototype.slice.call(document.querySelectorAll('#ctlCol button, #ctlCol input'));

  function setLocked(on) {
    $('ctlCol').classList.toggle('locked', on);
    lockables.forEach(function (e) { e.disabled = on; });
  }
  function renderCommButtons() {
    const busy = K.running || performance.now() - K.starting < 2500;
    $('bRun').disabled = busy;
    $('bStop').disabled = !K.running;
    $('commCard').classList.toggle('running', K.running);
  }
  function onCommission(m) {
    K.lastMsg = performance.now();
    if (m.status === 'running') {
      const first = !K.running;
      K.running = true; K.phase = m.phase; K.phases = m.phases || 6;
      K.tLeft = typeof m.t_left === 'number' ? m.t_left : 0; K.at = performance.now();
      if (first || m.phase !== K.lastPhase) { K.total = Math.max(0.5, K.tLeft); K.lastPhase = m.phase; } else K.total = Math.max(K.total, K.tLeft);
      BL.setText($('clPhase'), BL.commission.phaseLabel(m));
      BL.setText($('clTitle'), m.title || '');
      BL.setText($('clCap'), m.caption || '');
      Array.prototype.forEach.call(dots.children, function (d, i) { d.className = i + 1 < m.phase ? 'done' : i + 1 === m.phase ? 'cur' : ''; });
      setLocked(true);
      $('commCert').classList.remove('has');
    } else {
      K.running = false; K.lastPhase = -1;
      setLocked(false);
      if (m.status === 'done') showCert(m);
      else toast('Commissioning test stopped');
    }
    renderCommButtons();
  }
  function showCert(doc) {
    BL.commission.renderCert($('certBox'), doc);
    $('commCert').classList.toggle('has', doc && doc.status === 'done');
  }
  function loadCommission() {
    fetch('/commissioning.json', { cache: 'no-store' }).then(function (r) { return r.json(); }).then(function (d) {
      if (d && d.status === 'done' && !K.running) showCert(d);
    }).catch(function () { /* optional */ });
  }
  setInterval(function () {
    if (K.running) {
      const now = performance.now();
      if (now - K.lastMsg > 6000) { K.running = false; setLocked(false); renderCommButtons(); return; }   // server went quiet
      const left = Math.max(0, K.tLeft - (now - K.at) / 1000);
      $('clBar').style.width = (100 * Math.min(1, 1 - left / K.total)).toFixed(1) + '%';
      BL.setText($('clLeft'), left >= 0.05 ? left.toFixed(0) + ' s' : '');
    }
    renderCommButtons();
  }, 200);
  $('bCertToggle').addEventListener('click', function () {
    const hide = !$('certBox').hidden;
    $('certBox').hidden = hide;
    $('bCertToggle').textContent = hide ? 'Show certificate' : 'Hide certificate';
  });
  $('bRun').addEventListener('click', function () {
    if (send({ t: 'commission', action: 'start' })) { K.starting = performance.now(); toast('Commissioning test starting...'); } else toast('Not connected');
    renderCommButtons();
  });
  $('bStop').addEventListener('click', function () {
    if (send({ t: 'commission', action: 'stop' })) toast('Stopping test...'); else toast('Not connected');
  });

  /* ============================================================== controls */
  function renderMode() {
    const m = S.pendingMode || S.mode;
    $('mActive').classList.toggle('on', m === 'ACTIVE');
    $('mBypass').classList.toggle('on', m === 'BYPASS');
  }
  function setMode(mode) {
    S.pendingMode = mode; S.pendingAt = performance.now(); renderMode();
    if (send({ t: 'set_mode', mode: mode })) toast('Mode -> ' + mode); else toast('Not connected');
  }
  $('mActive').addEventListener('click', function () { setMode('ACTIVE'); });
  $('mBypass').addEventListener('click', function () { setMode('BYPASS'); });

  function bindRange(id, outId, fmt) {
    const el = $(id), out = $(outId);
    const upd = function () { out.textContent = fmt(+el.value); };
    el.addEventListener('input', upd); upd();
    return el;
  }
  const rDepth = bindRange('rDepth', 'oDepth', function (v) { return v.toFixed(2) + ' pu'; });
  const rDur = bindRange('rDur', 'oDur', function (v) { return Math.round(v) + ' ms'; });
  const rDf = bindRange('rDf', 'oDf', function (v) { return '−' + Math.abs(v).toFixed(2) + ' Hz'; });
  const rDfDur = bindRange('rDfDur', 'oDfDur', function (v) { return (v / 1000).toFixed(1) + ' s'; });

  $('bSag').addEventListener('click', function () {
    const ok = send({ t: 'inject', kind: 'sag', depth_pu: +rDepth.value, dur_ms: +rDur.value });
    toast(ok ? 'Sag injected: ' + (+rDepth.value).toFixed(2) + ' pu for ' + rDur.value + ' ms' : 'Not connected');
  });
  function showReplay(m) {
    if (!m || m.status !== 'done') return;
    BL.setText($('replayRes'), 'Last replay (' + m.mode + '): lowest ' + m.nadir_hz.toFixed(3) + ' Hz; response peak ' +
      m.ffr_peak_mw.toFixed(1) + ' MW, ' + m.ffr_mwh.toFixed(2) + ' MWh; ' + m.events + ' COMTRADE record(s).');
  }
  fetch('/replay.json').then(function (r) { return r.json(); }).then(showReplay).catch(function () { /* none yet */ });
  $('bReplay').addEventListener('click', function () {
    const ok = send({ t: 'replay', event: 'gb-2019-08-09', max_s: 120 });
    toast(ok ? 'Replaying the 9 Aug 2019 GB event (2 min)' : 'Not connected');
  });
  $('bFreq').addEventListener('click', function () {
    const ok = send({ t: 'inject', kind: 'freq', df_hz: +rDf.value, dur_ms: +rDfDur.value });
    toast(ok ? 'Frequency dip injected: ' + (+rDf.value).toFixed(2) + ' Hz for ' + (rDfDur.value / 1000).toFixed(1) + ' s' : 'Not connected');
  });
  $('tStress').addEventListener('click', function () {
    S.stress = !S.stress; $('tStress').classList.toggle('on', S.stress);
    send({ t: 'stress', on: S.stress });
    toast(S.stress ? 'OPS stress ON' : 'OPS stress OFF');
  });
  function stepRacks(d) {
    S.virtualRacks = Math.max(0, Math.min(12, S.virtualRacks + d));
    S.virtualPendingAt = performance.now();
    $('oRacks').textContent = String(S.virtualRacks);
    send({ t: 'virtual_racks', count: S.virtualRacks });
  }
  $('rMinus').addEventListener('click', function () { stepRacks(-1); });
  $('rPlus').addEventListener('click', function () { stepRacks(1); });

  /* ================================================================ events */
  function loadEvents() {
    fetch('/events/').then(function (r) { return r.json(); }).then(function (list) {
      list.forEach(function (e) { onEvent(e, false); });
      renderEvents();
    }).catch(function () { /* ignore */ });
  }
  function onEvent(e, live) {
    if (events.some(function (x) { return x.id === e.id; })) return;
    events.push({ id: e.id, ts: e.ts, kind: e.kind, detail: e.detail, at: live ? new Date() : (e.ts > 1e9 ? new Date(e.ts * 1000) : null) });
    events.sort(function (a, b) { return a.id < b.id ? -1 : 1; });
    renderEvents();
    if (live) { toast('New event ' + e.id + ' (' + e.kind + ')'); selectEvent(e.id); }
  }
  function renderEvents() {
    const box = $('evlist');
    if (!events.length) { box.innerHTML = '<div class="vmsg" style="position:static;padding:24px">No events yet. Inject a sag to record one.</div>'; return; }
    box.textContent = '';
    events.slice().reverse().forEach(function (e) {
      const d = document.createElement('div');
      d.className = 'ev' + (e.id === selected ? ' sel' : '') + (acked.has(e.id) ? ' acked' : '');
      const k = ['SAG', 'FREQ', 'OSC'].indexOf(e.kind) >= 0 ? e.kind : 'OTHER';
      d.innerHTML = '<div class="eid">' + e.id + '</div><div><span class="pill ' + k + '">' + e.kind + '</span></div>' +
        '<div class="edet"></div><button class="btn ack">' + (acked.has(e.id) ? 'ACKED' : 'ACKNOWLEDGE') + '</button>';
      const det = d.children[2];
      det.textContent = e.detail;
      const tm = document.createElement('span'); tm.className = 'etime';
      tm.textContent = e.at ? BL.fmt.hms(e.at) : '--';
      det.appendChild(tm);
      d.addEventListener('click', function () { selectEvent(e.id); });
      const ab = d.children[3];
      if (acked.has(e.id)) ab.classList.add('done');
      ab.addEventListener('click', function (ev) {
        ev.stopPropagation();
        acked.add(e.id);
        try { localStorage.setItem('bl_acked', JSON.stringify(Array.from(acked))); } catch (x) { /* ignore */ }
        send({ t: 'ack', id: e.id });
        renderEvents();
      });
      box.appendChild(d);
    });
  }

  /* ========================================================== COMTRADE I/O */
  function parseStamp(s) {
    const m = /(\d+)\/(\d+)\/(\d+)\s*,\s*(\d+):(\d+):([\d.]+)/.exec(s || '');
    if (!m) return NaN;
    return Date.UTC(+m[3], +m[2] - 1, +m[1], +m[4], +m[5], 0) + parseFloat(m[6]) * 1000;
  }
  /** Parse a C37.111 .cfg text into a channel description. */
  function parseCfg(text) {
    const L = text.split(/\r?\n/).map(function (s) { return s.trim(); }).filter(function (s) { return s.length; });
    let i = 0;
    const h = L[i++].split(',');
    const cfg = { station: h[0], device: h[1], rev: h[2] || '1991', analog: [], digital: [], rates: [] };
    const tt = L[i++].split(',');
    const nA = parseInt(tt[1], 10), nD = parseInt(tt[2], 10) || 0;
    for (let a = 0; a < nA; a++) {
      const f = L[i++].split(',');
      cfg.analog.push({ id: f[1], ph: f[2], unit: f[4], a: parseFloat(f[5]), b: parseFloat(f[6]),
        pri: parseFloat(f[10]) || 1, sec: parseFloat(f[11]) || 1, ps: (f[12] || 'P').trim().toUpperCase() });
    }
    for (let d = 0; d < nD; d++) { const f = L[i++].split(','); cfg.digital.push({ id: f[1] }); }
    cfg.lf = parseFloat(L[i++]);
    const nr = parseInt(L[i++], 10) || 1;
    for (let r = 0; r < nr; r++) { const f = L[i++].split(','); cfg.rates.push({ samp: parseFloat(f[0]), end: parseInt(f[1], 10) }); }
    cfg.first = parseStamp(L[i++]); cfg.trigger = parseStamp(L[i++]);
    cfg.ftype = (L[i++] || 'ASCII').toUpperCase();
    const tm = parseFloat(L[i]);
    cfg.timemult = isFinite(tm) && cfg.rev !== '1991' ? tm : 1;
    return cfg;
  }
  /** Parse an ASCII .dat using the cfg: engineering value = a*x + b (secondary->primary if PS = S). */
  function parseDat(text, cfg) {
    const lines = text.split(/\r?\n/);
    const nA = cfg.analog.length, nD = cfg.digital.length;
    const total = lines.length;
    const t = new Float64Array(total), an = [], dg = [];
    for (let c = 0; c < nA; c++) an.push(new Float32Array(total));
    for (let d = 0; d < nD; d++) dg.push(new Uint8Array(total));
    const fs = cfg.rates.length ? cfg.rates[0].samp : 1;
    let n = 0;
    for (let li = 0; li < total; li++) {
      const ln = lines[li]; if (!ln) continue;
      const f = ln.split(',');
      if (f.length < 2 + nA) continue;
      const us = parseFloat(f[1]);
      t[n] = isFinite(us) ? us * cfg.timemult * 1e-6 : (parseInt(f[0], 10) - 1) / fs;
      for (let c = 0; c < nA; c++) {
        const ch = cfg.analog[c];
        let v = ch.a * parseFloat(f[2 + c]) + ch.b;
        if (ch.ps === 'S') v *= ch.pri / ch.sec;
        an[c][n] = v;
      }
      for (let d = 0; d < nD; d++) dg[d][n] = parseInt(f[2 + nA + d], 10) ? 1 : 0;
      n++;
    }
    return { n: n, t: t, an: an, dg: dg };
  }
  function buildRecord(cfg, dat) {
    const rec = { cfg: cfg, n: dat.n, t: dat.t, an: dat.an, dg: dat.dg, trigT: 0 };
    let ti = -1;
    for (let d = 0; d < cfg.digital.length; d++) {
      if (/TRIG/i.test(cfg.digital[d].id)) {
        for (let i = 1; i < dat.n; i++) if (dat.dg[d][i] && !dat.dg[d][i - 1]) { ti = i; break; }
        break;
      }
    }
    rec.trigT = ti >= 0 ? dat.t[ti] : (isFinite(cfg.trigger) && isFinite(cfg.first) ? dat.t[0] + (cfg.trigger - cfg.first) / 1000 : dat.t[0]);
    rec.rt = -1;
    for (let d = 0; d < cfg.digital.length; d++) if (/RT/i.test(cfg.digital[d].id)) rec.rt = d;
    rec.ch = function (name) {
      for (let c = 0; c < cfg.analog.length; c++) if (cfg.analog[c].id.toUpperCase() === name) return c;
      return -1;
    };
    return rec;
  }

  function selectEvent(id) {
    selected = id; renderEvents();
    const ev = events.filter(function (e) { return e.id === id; })[0];
    $('vTitle').textContent = 'COMTRADE ' + id + (ev ? ' · ' + ev.kind : '');
    const msg = $('vMsg'); msg.style.display = 'flex'; msg.textContent = 'Loading ' + id + '...';
    Promise.all([fetch('/events/' + id + '.cfg').then(chk), fetch('/events/' + id + '.dat').then(chk)])
      .then(function (txt) {
        if (selected !== id) return;
        const cfg = parseCfg(txt[0]);
        rec = buildRecord(cfg, parseDat(txt[1], cfg));
        msg.style.display = 'none';
        const pre = rec.trigT - rec.t[0], post = rec.t[rec.n - 1] - rec.trigT;
        $('vInfo').textContent = cfg.station + ' · ' + rec.n + ' samples @ ' + (cfg.rates[0] ? cfg.rates[0].samp : '?') + ' Hz · pre-trigger ' +
          pre.toFixed(2) + ' s, post-trigger ' + post.toFixed(2) + ' s · IEEE C37.111-' + cfg.rev + ' ' + cfg.ftype + '. Drag across the plot to read values.';
        cursorT = null; drawScope();
      })
      .catch(function (e) { rec = null; msg.style.display = 'flex'; msg.textContent = 'Could not load ' + id + ': ' + e.message; drawScope(); });
  }
  function chk(r) { if (!r.ok) throw new Error('HTTP ' + r.status); return r.text(); }

  /* ================================================================== scope */
  const PANELS = [
    { title: 'Voltage', unit: 'kV', ch: ['VA', 'VB', 'VC'], col: [C.amber, C.green, C.blue], h: 0.30, sym: true },
    { title: 'Current', unit: 'kA', ch: ['IA'], col: [C.cyan], h: 0.22, sym: true },
    { title: 'Power', unit: 'MW', ch: ['P'], col: [C.violet], h: 0.24 },
    { title: 'Frequency', unit: 'Hz', ch: ['F'], col: [C.red], h: 0.24, fmin: 0.1 },
  ];
  document.querySelectorAll('.chipbtn').forEach(function (b) {
    b.addEventListener('click', function () {
      zoom = b.getAttribute('data-zoom');
      document.querySelectorAll('.chipbtn').forEach(function (x) { x.classList.toggle('on', x === b); });
      drawScope();
    });
  });

  function drawScope() {
    const f = BL.fit($('cScope')), ctx = f.ctx, w = f.w, h = f.h;
    ctx.clearRect(0, 0, w, h);
    if (!rec) return;
    const L = 74, R = 12, T = 4, B = 26, gap = 6;
    const t0 = rec.t[0] - rec.trigT, t1 = rec.t[rec.n - 1] - rec.trigT;
    let x0 = t0, x1 = t1;
    if (zoom !== 'full') { const z = parseFloat(zoom); x0 = Math.max(t0, -z); x1 = Math.min(t1, z); }
    const X = function (t) { return L + (t - x0) / (x1 - x0) * (w - L - R); };
    // sample index range
    let i0 = 0, i1 = rec.n - 1;
    while (i0 < rec.n - 1 && rec.t[i0] - rec.trigT < x0) i0++;
    while (i1 > 0 && rec.t[i1] - rec.trigT > x1) i1--;
    const usable = h - T - B - gap * (PANELS.length - 1);
    let y = T;
    const boxes = [];
    PANELS.forEach(function (p) {
      const box = { x: L, y: y, w: w - L - R, h: Math.round(usable * p.h) };
      boxes.push(box); y += box.h + gap;
      const idx = p.ch.map(function (n) { return rec.ch(n); }).filter(function (c) { return c >= 0; });
      ctx.fillStyle = '#0b1118'; ctx.fillRect(box.x, box.y, box.w, box.h);
      // pre-trigger shade + ride-through shade
      const xt = X(0);
      if (xt > box.x) { ctx.fillStyle = 'rgba(255,255,255,0.035)'; ctx.fillRect(box.x, box.y, Math.min(xt, box.x + box.w) - box.x, box.h); }
      if (rec.rt >= 0) {
        ctx.fillStyle = 'rgba(255,176,46,0.12)';
        let s = -1;
        for (let i = i0; i <= i1 + 1; i++) {
          const on = i <= i1 && rec.dg[rec.rt][i];
          if (on && s < 0) s = i;
          if (!on && s >= 0) { const xa = X(rec.t[s] - rec.trigT), xb = X(rec.t[i - 1] - rec.trigT); ctx.fillRect(xa, box.y, Math.max(2, xb - xa), box.h); s = -1; }
        }
      }
      if (!idx.length) return;
      // y range
      let lo = Infinity, hi = -Infinity;
      idx.forEach(function (c) { const a = rec.an[c]; for (let i = i0; i <= i1; i++) { if (a[i] < lo) lo = a[i]; if (a[i] > hi) hi = a[i]; } });
      if (p.sym) { const m = Math.max(Math.abs(lo), Math.abs(hi)) * 1.08; lo = -m; hi = m; }
      else { const pad = (hi - lo) * 0.1 || 0.5; lo -= pad; hi += pad; if (p.fmin && hi - lo < p.fmin) { const mid = (hi + lo) / 2; lo = mid - p.fmin / 2; hi = mid + p.fmin / 2; } }
      const nr = BL.niceRange(lo, hi, Math.max(2, Math.floor(box.h / 34)));
      lo = nr.lo; hi = nr.hi;
      const Y = function (v) { return box.y + box.h - (v - lo) / (hi - lo) * box.h; };
      ctx.font = '600 13px Inter, Segoe UI, sans-serif'; ctx.textAlign = 'right'; ctx.textBaseline = 'middle';
      for (let v = lo; v <= hi + 1e-9; v += nr.step) {
        ctx.strokeStyle = C.grid; ctx.lineWidth = 1; ctx.beginPath(); ctx.moveTo(box.x, Math.round(Y(v)) + .5); ctx.lineTo(box.x + box.w, Math.round(Y(v)) + .5); ctx.stroke();
        if (Y(v) > box.y + 7 && Y(v) < box.y + box.h - 7) { ctx.fillStyle = C.dim; ctx.fillText(+v.toPrecision(5) + '', box.x - 6, Y(v)); }
      }
      const envelope = (i1 - i0 + 1) / Math.max(1, Math.floor(box.w)) > 1.5;
      p.ch.forEach(function (n, k) {
        const c = rec.ch(n); if (c < 0) return;
        if (envelope && k > 0) return;       // phases overlap as envelopes: draw the first, zoom for all three
        plotChannel(ctx, rec, c, i0, i1, box, x0, x1, Y, p.col[k]);
      });
      // panel label (+ cursor readout)
      ctx.textAlign = 'left'; ctx.textBaseline = 'top'; ctx.font = '700 13px Inter, Segoe UI, sans-serif';
      ctx.fillStyle = C.dim; let lx = box.x + 8;
      const head = p.title + ' (' + p.unit + ')' + (envelope && p.ch.length > 1 ? ' envelope - zoom for waveforms' : '');
      ctx.fillText(head, lx, box.y + 4); lx += ctx.measureText(head).width + 14;
      if (cursorT !== null) {
        const ci = indexAt(cursorT);
        p.ch.forEach(function (n, k) {
          const c = rec.ch(n); if (c < 0) return;
          const s = n + ' ' + rec.an[c][ci].toFixed(p.unit === 'Hz' ? 4 : p.unit === 'kA' ? 4 : 2);
          ctx.fillStyle = p.col[k]; ctx.fillText(s, lx, box.y + 4); lx += ctx.measureText(s).width + 12;
        });
      }
    });
    // time axis
    const bottom = boxes[boxes.length - 1].y + boxes[boxes.length - 1].h;
    const tr = BL.niceRange(x0, x1, 8);
    ctx.font = '600 13px Inter, Segoe UI, sans-serif'; ctx.textAlign = 'center'; ctx.textBaseline = 'top';
    for (let v = tr.lo; v <= x1 + 1e-9; v += tr.step) {
      if (v < x0 - 1e-9) continue;
      const x = X(v);
      ctx.strokeStyle = C.grid; ctx.beginPath(); ctx.moveTo(Math.round(x) + .5, T); ctx.lineTo(Math.round(x) + .5, bottom); ctx.stroke();
      ctx.fillStyle = C.dim; ctx.fillText((Math.abs(v) < 1e-9 ? '0' : (v > 0 ? '+' : '−') + Math.abs(+v.toFixed(3))) + ' s', x, bottom + 6);
    }
    // trigger marker
    if (x0 <= 0 && x1 >= 0) {
      const xt = X(0);
      ctx.save(); ctx.strokeStyle = C.amber; ctx.lineWidth = 2; ctx.setLineDash([7, 5]);
      ctx.beginPath(); ctx.moveTo(xt, T); ctx.lineTo(xt, bottom); ctx.stroke(); ctx.restore();
      ctx.font = '800 12px Inter, Segoe UI, sans-serif'; ctx.fillStyle = C.amber; ctx.textAlign = 'left'; ctx.textBaseline = 'bottom';
      ctx.fillText('TRIGGER', xt + 5, bottom - 3);
      ctx.fillStyle = C.faint; ctx.textAlign = 'right'; ctx.fillText('PRE-TRIGGER', xt - 6, bottom - 3);
      ctx.textAlign = 'left'; ctx.fillText('POST-TRIGGER', xt + 80, bottom - 3);
    }
    if (cursorT !== null && cursorT >= x0 && cursorT <= x1) {
      const xc = X(cursorT);
      ctx.strokeStyle = 'rgba(255,255,255,0.7)'; ctx.lineWidth = 1; ctx.beginPath(); ctx.moveTo(xc + .5, T); ctx.lineTo(xc + .5, bottom); ctx.stroke();
      ctx.font = '700 13px Inter, Segoe UI, sans-serif'; ctx.fillStyle = '#fff'; ctx.textAlign = 'center'; ctx.textBaseline = 'top';
      ctx.fillText((cursorT >= 0 ? '+' : '−') + Math.abs(cursorT * 1000).toFixed(1) + ' ms', Math.max(L + 40, Math.min(w - R - 40, xc)), bottom + 6 + 0);
    }
    scopeGeom = { L: L, R: R, w: w, x0: x0, x1: x1 };
  }
  let scopeGeom = null;

  function indexAt(tRel) {
    const target = tRel + rec.trigT;
    let lo = 0, hi = rec.n - 1;
    while (lo < hi) { const mid = (lo + hi) >> 1; if (rec.t[mid] < target) lo = mid + 1; else hi = mid; }
    return lo;
  }

  /** Waveform polyline when zoomed in; min/max envelope per pixel column when samples outnumber pixels. */
  function plotChannel(ctx, rec, c, i0, i1, box, x0, x1, Y, color) {
    const a = rec.an[c], npx = Math.max(1, Math.floor(box.w));
    const spp = (i1 - i0 + 1) / npx;
    ctx.save(); ctx.beginPath(); ctx.rect(box.x, box.y, box.w, box.h); ctx.clip();
    if (spp > 1.5) {
      ctx.fillStyle = color; ctx.globalAlpha = 0.8;
      for (let px = 0; px < npx; px++) {
        const s = i0 + Math.floor(px * spp), e = Math.min(i1, i0 + Math.floor((px + 1) * spp));
        let mn = Infinity, mx = -Infinity;
        for (let i = s; i <= e; i++) { const v = a[i]; if (v < mn) mn = v; if (v > mx) mx = v; }
        const ya = Y(mx), yb = Y(mn);
        ctx.fillRect(box.x + px, ya, 1, Math.max(1.2, yb - ya));
      }
    } else {
      ctx.strokeStyle = color; ctx.lineWidth = 2; ctx.lineJoin = 'round'; ctx.beginPath();
      for (let i = i0; i <= i1; i++) {
        const x = box.x + (rec.t[i] - rec.trigT - x0) / (x1 - x0) * box.w;
        if (i === i0) ctx.moveTo(x, Y(a[i])); else ctx.lineTo(x, Y(a[i]));
      }
      ctx.stroke();
    }
    ctx.restore();
  }

  const scope = $('cScope');
  function pointer(e) {
    if (!rec || !scopeGeom) return;
    const r = scope.getBoundingClientRect();
    const px = (e.clientX - r.left) / r.width * scopeGeom.w;
    const t = scopeGeom.x0 + (px - scopeGeom.L) / (scopeGeom.w - scopeGeom.L - scopeGeom.R) * (scopeGeom.x1 - scopeGeom.x0);
    cursorT = Math.max(scopeGeom.x0, Math.min(scopeGeom.x1, t));
    drawScope();
  }
  scope.addEventListener('pointerdown', pointer);
  scope.addEventListener('pointermove', function (e) { if (e.pressure > 0 || e.pointerType === 'mouse') pointer(e); });
  scope.addEventListener('dblclick', function () { cursorT = null; drawScope(); });
  window.addEventListener('resize', function () { drawScope(); });
  window.addEventListener('orientationchange', function () { setTimeout(drawScope, 200); });

  // test hooks
  window.BallastConsole = { parseCfg: parseCfg, parseDat: parseDat, selectEvent: selectEvent };
})();
