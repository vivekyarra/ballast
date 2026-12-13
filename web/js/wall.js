/* Ballast control-room wall (TV, 1920x1080 stage scaled to fit). */
(function () {
  'use strict';
  const $ = function (id) { return document.getElementById(id); };
  const C = { cyan: '#3fb8ff', green: '#2fd27a', amber: '#ffb02e', red: '#ff4d5e', violet: '#a58bff', blue: '#5b9dff',
              dim: '#8798ab', faint: '#566478', grid: 'rgba(255,255,255,0.07)' };
  const SPAN = 60;                         // seconds of history in the traces
  const OSC_ALARM_MW = 6, OSC_CLEAR_MW = 3;  // must match target/ctl/ctl.c
  const CH = { P: 0, ESS: 1, V: 2, F: 3, RT: 4 };
  const ts = new BL.TimeSeries(1500, 5);   // 60 s at 20 Hz + margin
  const S = { tel: null, ready: false };
  const spec = { target: new Float32Array(200), disp: new Float32Array(200), f0: 0.1, df: 0.1, ymax: 10 };
  const view = { p: { lo: 0, hi: 120 }, f: { lo: 59.9, hi: 60.1 } };
  const events = [];

  /* ------------------------------------------------------------ stage scaling */
  const stage = $('stage');
  function fitStage() {
    const s = Math.min(window.innerWidth / 1920, window.innerHeight / 1080);
    stage.style.transform = 'translate(' + ((window.innerWidth - 1920 * s) / 2) + 'px,' + ((window.innerHeight - 1080 * s) / 2) + 'px) scale(' + s + ')';
  }
  window.addEventListener('resize', fitStage); fitStage();

  /* ---------------------------------------------------------------- connection */
  const conn = BL.connect('/ws/ui', {
    onstatus: function (s) {
      const el = $('conn');
      BL.setClass(el, 'conn ' + s);
      BL.setText(el, s === 'open' ? 'LIVE' : s === 'connecting' ? 'CONNECTING' : 'DISCONNECTED');
      document.body.classList.toggle('down', s !== 'open');
      if (s === 'open') loadEvents();
    },
    onmessage: function (m) {
      if (m.t === 'telemetry') onTelemetry(m);
      else if (m.t === 'spectrum') onSpectrum(m);
      else if (m.t === 'event') onEvent(m, true);
      else if (m.t === 'commission') onCommission(m);
      else if (m.t === 'replay') onReplayDone(m);
    },
  }, { staleMs: 3500 });

  /* ----------------------------------------------------------------- telemetry */
  function onTelemetry(m) {
    S.tel = m;
    replayBanner(m);
    ts.push(performance.now(), m.p_mw, m.ess_mw, m.v_pu, m.f_hz, m.rt_state && m.rt_state !== 'NORMAL' ? 1 : 0);

    BL.setText($('pBig').firstChild, BL.fmt.fix(m.p_mw, 1));
    BL.setText($('vBig').firstChild, BL.fmt.fix(m.v_pu, 3));
    BL.setText($('fBig').firstChild, BL.fmt.fix(m.f_hz, 3));
    BL.setText($('rampBig').firstElementChild, typeof m.ramp_mw_s === 'number' ? (m.ramp_mw_s < 10 ? m.ramp_mw_s.toFixed(1) : Math.round(m.ramp_mw_s)) : '--');
    renderScore(m.score);
    $('vBig').classList.toggle('warnc', m.v_pu < 0.9);
    $('fBig').classList.toggle('warnc', Math.abs(m.f_hz - 60) > 0.05);

    // badges
    const mode = $('bMode');
    BL.setClass(mode, 'badge ' + (m.mode === 'ACTIVE' ? 'ok' : 'bad'));
    BL.setText(mode.lastChild, m.mode);
    const rt = $('bRt'), rs = m.rt_state || 'NORMAL';
    BL.setClass(rt, 'badge ' + (rs === 'NORMAL' ? 'ok' : rs === 'STAGGER' ? 'info' : 'warn'));
    BL.setText(rt.lastChild, rs);
    const essb = $('bEss');
    BL.setClass(essb, 'badge neutral');
    BL.setText(essb.lastChild, Math.round(m.soc * 100) + '%  ' + (m.ess_mw >= 0 ? '+' : '−') + Math.abs(m.ess_mw).toFixed(1) + ' MW');

    // oscillation
    const oscPresent = m.osc_alarm || m.osc_amp_mw >= OSC_CLEAR_MW;   /* else the "peak" is just noise */
    BL.setText($('oHz').firstChild, oscPresent && m.osc_hz > 0 ? BL.fmt.fix(m.osc_hz, 2) : '--');
    BL.setText($('oAmp').firstChild, BL.fmt.fix(m.osc_amp_mw, 1));
    const al = $('alarm');
    BL.setClass(al, 'alarm' + (m.osc_alarm ? ' on' : ''));
    BL.setText($('alarmTxt'), m.osc_alarm ? 'OSCILLATION ALARM' : 'NO SUSTAINED OSCILLATION');
    BL.setText($('alarmVal'), m.osc_alarm ? BL.fmt.fix(m.osc_hz, 2) + ' Hz  /  ' + BL.fmt.fix(m.osc_amp_mw, 1) + ' MW' : '');

    renderRacks(m.racks || []);
    renderCounters(m);
  }

  function onSpectrum(m) {
    const n = Math.min(200, m.amp.length);
    spec.f0 = m.f0; spec.df = m.df;
    for (let i = 0; i < n; i++) spec.target[i] = m.amp[i];
  }

  /* --------------------------------------------------------------------- racks */
  const rackEls = {};
  let rackKey = '';
  const STATE_TXT = { busy: 'COMPUTING', filler: 'FILLER', idle: 'IDLE', ups: 'ON UPS', offline: 'OFFLINE' };
  function renderRacks(list) {
    const key = list.map(function (r) { return r.id; }).join(',');
    const grid = $('rgrid');
    if (key !== rackKey) {
      rackKey = key;
      grid.textContent = '';
      for (const k in rackEls) delete rackEls[k];
      if (!list.length) {
        grid.innerHTML = '<div class="empty">Waiting for racks... open /rack.html on a phone</div>';
      }
      list.forEach(function (r) {
        const d = document.createElement('div');
        d.className = 'tile idle';
        d.innerHTML = '<div class="lbl"></div><div><div class="st"></div><div class="dev"></div></div><div class="tfoot"><div class="pw num"></div><span class="src"></span></div>';
        grid.appendChild(d);
        const body = d.children[1], ft = d.children[2];
        rackEls[r.id] = { el: d, src: ft.children[1], lbl: d.children[0], st: body.children[0], dev: body.children[1], pw: ft.children[0] };
      });
    }
    const phones = list.filter(function (r) { return r.src === 'phone' && r.online; }).length;
    BL.setText($('rCount'), '· ' + list.length + ' online' + (phones ? ' · ' + phones + ' phone' + (phones > 1 ? 's' : '') : ''));
    list.forEach(function (r) {
      const e = rackEls[r.id]; if (!e) return;
      const st = !r.online ? 'offline' : r.on_ups ? 'ups' : r.busy ? 'busy' : r.filler > 0 ? 'filler' : 'idle';
      BL.setClass(e.el, 'tile ' + st);
      BL.setText(e.src, r.src === 'phone' ? 'PHONE' : r.src === 'gpu' ? 'GPU' : 'VIRTUAL');
      BL.setText(e.lbl, r.label);
      BL.setText(e.st, STATE_TXT[st]);
      BL.setText(e.dev, (r.name || '') +
        (r.src === 'gpu' && typeof r.gpu_w === 'number' ? ' · ' + r.gpu_w.toFixed(0) + ' W measured' : '') +
        (r.offset_ms > 0 ? ' · +' + Math.round(r.offset_ms) + ' ms' : ''));
      BL.setHTML(e.pw, BL.fmt.fix(r.p_mw, 1) + '<small>MW</small>');
    });
  }

  /* ---------------------------------------------------------------- scoreboard */
  const scoreRows = Array.prototype.slice.call($('stable').querySelectorAll('.sr'));
  const SCORE_FMT = {
    osc_mw: function (v) { return v.toFixed(1); },
    racks_dropped: function (v) { return String(Math.round(v)); },
    ramp_mw_s: function (v) { return String(Math.round(v)); },
  };
  function renderScore(sc) {
    const off = sc && sc.bypass || {}, on = sc && sc.active || {};
    let any = false, all = true;
    scoreRows.forEach(function (row) {
      const k = row.getAttribute('data-k'), f = SCORE_FMT[k];
      const a = typeof off[k] === 'number' ? off[k] : null, b = typeof on[k] === 'number' ? on[k] : null;
      if (a !== null || b !== null) any = true;
      if (a === null || b === null) all = false;
      BL.setText(row.children[1], a === null ? '--' : f(a));
      BL.setText(row.children[2], b === null ? '--' : f(b));
      let gain = '', cls = 'gain num';
      if (a !== null && b !== null) {
        if (a > 0 && b < a) { gain = '−' + Math.round((a - b) / a * 100) + '%'; cls += ' good'; }
        else if (a === 0 && b === 0) { gain = 'none lost'; cls += ' good small'; }
        else if (b > a) { gain = '+' + (a > 0 ? Math.round((b - a) / a * 100) + '%' : '↑'); cls += ' badg'; }
      }
      BL.setText(row.children[3], gain); BL.setClass(row.children[3], cls);
      BL.setClass(row.children[1], 'off num' + (a !== null && (b === null || a > b) ? ' hot' : ''));
      BL.setClass(row.children[2], 'on num' + (a !== null && b !== null && b < a ? ' hot' : ''));
    });
    BL.setText($('scoreNote'), !any ? 'no test run yet' : all ? 'last commissioning run' : 'measuring...');
  }

  /* ------------------------------------------------------- commissioning banner */
  const cm = { shown: false, phase: -1, total: 1, tLeft: 0, at: 0, lastMsg: 0, swapTimer: null };
  const banner = $('banner'), bnIn = $('bnIn');
  function fillBanner(m) {
    BL.setText($('bnPhase'), BL.commission.phaseLabel(m));
    BL.setText($('bnTitle'), m.title || '');
    BL.setText($('bnCap'), m.caption || '');
    const t = (m.title || '').toUpperCase();
    BL.setClass(banner, 'banner show' + (/OFF/.test(t) ? ' off' : /\bON\b/.test(t) ? ' on' : '') + ((m.caption || '').length > 96 ? ' long' : ''));
  }
  function onCommission(m) {
    cm.lastMsg = performance.now();
    if (m.status === 'running') {
      hideCert();
      cm.tLeft = typeof m.t_left === 'number' ? m.t_left : 0; cm.at = performance.now();
      if (m.phase !== cm.phase) { cm.phase = m.phase; cm.total = Math.max(0.5, cm.tLeft); }
      else cm.total = Math.max(cm.total, cm.tLeft);
      if (!cm.shown) {
        cm.shown = true; fillBanner(m); document.body.classList.add('commissioning');
        bnIn.classList.remove('swap');
      } else if (m.phase !== cm.shownPhase) {                  // cross-fade between phases
        clearTimeout(cm.swapTimer);
        bnIn.classList.add('swap');
        cm.swapTimer = setTimeout(function () { fillBanner(m); bnIn.classList.remove('swap'); }, 320);
      }
      cm.shownPhase = m.phase;
    } else {
      endBanner();
      if (m.status === 'done') showCert(m);
    }
  }
  function endBanner() {
    cm.shown = false; cm.phase = -1; cm.shownPhase = undefined; clearTimeout(cm.swapTimer);
    document.body.classList.remove('commissioning'); bnIn.classList.remove('swap');
    BL.setClass(banner, 'banner');
  }
  function tickBanner() {
    if (!cm.shown) return;
    const now = performance.now();
    if (now - cm.lastMsg > 5000) { endBanner(); return; }       // server went quiet
    const left = Math.max(0, cm.tLeft - (now - cm.at) / 1000);
    $('bnBar').style.width = (100 * Math.min(1, Math.max(0, 1 - left / cm.total))).toFixed(1) + '%';
    BL.setText($('bnLeft'), left >= 0.05 ? left.toFixed(0) + ' s' : '');
  }
  setInterval(tickBanner, 100);

  /* ------------------------------------------------------- real-event replay banner */
  const rp = { shown: false, until: 0 };
  function showReplayBanner(label, title, cap, cls, frac, left) {
    BL.setText($('bnPhase'), label); BL.setText($('bnTitle'), title); BL.setText($('bnCap'), cap);
    BL.setClass(banner, 'banner show replay' + (cls ? ' ' + cls : '') + (cap.length > 96 ? ' long' : ''));
    $('bnBar').style.width = (100 * frac).toFixed(1) + '%';
    BL.setText($('bnLeft'), left);
    document.body.classList.add('commissioning');
    rp.shown = true;
  }
  function replayBanner(m) {
    if (cm.shown) return;                              // commissioning owns the banner
    const r = m.replay;
    if (r) {
      const act = m.mode === 'ACTIVE';
      const cap = 'Recorded GB grid frequency (NESO 1-second data), applied to this 60 Hz model: ' + m.f_hz.toFixed(2) + ' Hz. ' +
        (act ? 'Ballast answers with ' + Math.max(0, m.ffr_mw).toFixed(0) + ' MW from storage.' : 'Ballast is in BYPASS: no response.');
      showReplayBanner('REAL EVENT', r.name.replace(/\s*\(.*\)$/, ''), cap, act ? 'on' : 'off',
                       Math.min(1, r.t_s / Math.max(1, r.dur_s)), Math.max(0, r.dur_s - r.t_s).toFixed(0) + ' s');
    } else if (rp.shown && performance.now() > rp.until) {
      rp.shown = false; endBanner();
    }
  }
  function onReplayDone(m) {
    if (m.status !== 'done' || cm.shown) return;
    const cap = 'Lowest frequency ' + m.nadir_hz.toFixed(2) + ' Hz. ' + (m.mode === 'ACTIVE'
      ? 'Ballast delivered up to ' + m.ffr_peak_mw.toFixed(0) + ' MW (' + m.ffr_mwh.toFixed(2) + ' MWh) of frequency response.'
      : 'Ballast was in BYPASS and delivered no response.') + ' ' + m.events + ' COMTRADE record(s). Supported by National Energy SO Open Data.';
    showReplayBanner('REPLAY DONE', m.name.replace(/\s*\(.*\)$/, ''), cap, m.mode === 'ACTIVE' ? 'on' : 'off', 1, '');
    rp.until = performance.now() + 15000;
  }

  /* --------------------------------------------------------------- certificate */
  const certOv = $('certOv');
  let certTimer = null;
  const CERT_MS = 20000;
  function showCert(m) {
    BL.commission.renderCert($('certBox'), m);
    const bar = $('certBar');
    bar.style.transition = 'none'; bar.style.width = '100%';
    certOv.classList.add('show');
    void bar.offsetWidth;
    bar.style.transition = 'width ' + CERT_MS + 'ms linear'; bar.style.width = '0%';
    clearTimeout(certTimer); certTimer = setTimeout(hideCert, CERT_MS);
  }
  function hideCert() { clearTimeout(certTimer); certOv.classList.remove('show'); }
  certOv.addEventListener('click', hideCert);

  /* ------------------------------------------------------------- join-as-a-rack */
  (function () {
    const url = location.protocol + '//' + location.host + '/rack.html';
    const safe = url.replace(/[&<>"]/g, function (c) { return '&#' + c.charCodeAt(0) + ';'; });
    BL.setHTML($('joinUrl'), safe.replace('/rack.html', '<wbr>/rack.html'));
    if (location.protocol.indexOf('http') === 0) BL.qr.draw($('cQr'), url, { px: 176 });
    if (/^(localhost|127\.|\[::1\])/.test(location.hostname)) $('join').classList.add('local');
  })();

  /* ------------------------------------------------------------------ counters */
  const tickHist = [];
  function renderCounters(m) {
    const c = m.counters || {};
    BL.setText($('cSamples'), BL.fmt.int(c.samples));
    BL.setText($('cLost'), BL.fmt.int(c.lost));
    BL.setClass($('cLostCard'), 'card ' + (c.lost > 0 ? 'bad' : 'good'));
    /* rolling 10 s window: % of control wake-ups within 1 ms (lateness histogram buckets < 1000 us)
       and % of ticks on time; since-boot totals stay visible as counts */
    const now = performance.now();
    const h = Array.isArray(m.ctl_late_hist) ? m.ctl_late_hist : null;
    tickHist.push({ t: now, ticks: c.ctl_ticks, missed: c.ctl_missed, h: h });
    while (tickHist.length > 2 && now - tickHist[0].t > 10000) tickHist.shift();
    const a = tickHist[0], b = tickHist[tickHist.length - 1];
    if (b !== a && b.ticks > a.ticks) {
      const onT = 100 * (1 - (b.missed - a.missed) / (b.ticks - a.ticks));
      BL.setText($('cOnTime'), onT.toFixed(1));
      BL.setClass($('cOnTimeCard'), 'card ' + (onT >= 99 ? 'good' : onT >= 90 ? 'warn' : 'bad'));
    }
    BL.setText($('cMissed'), BL.fmt.int(c.ctl_missed));
    BL.setText($('cTicksTot'), 'of ' + BL.fmt.int(c.ctl_ticks) + ' since start');
    BL.setText($('cEvents'), c.events ? '· ' + BL.fmt.int(c.events) + ' recorded' : '');
    renderSched(m);
  }

  const SCHED_ORDER = [['plant', 'ballast-plant'], ['rec', 'ballast-rec'], ['ctl', 'ballast-ctl'], ['ops', 'ballast-ops']];
  function renderSched(m) {
    const sc = m.sched || {};
    BL.setHTML($('sched'), SCHED_ORDER.map(function (p) {
      const note = p[0] === 'ops' && m.stress && m.escalation ?
        '<em class="' + (m.escalation === 'refused' ? 'ok' : 'bad') + '">FIFO 99 ' + (m.escalation === 'refused' ? 'refused' : m.escalation) + '</em>' : '';
      return '<div class="srow"><span>' + p[1] + note + '</span><b>' + (sc[p[0]] || '--') + '</b></div>';
    }).join(''));
    BL.setText($('cExec'), m.ctl_exec_us === undefined ? '--' : BL.fmt.fix(m.ctl_exec_us, 1));
    BL.setText($('cWcet'), m.ctl_wcet_us === undefined ? '--' : BL.fmt.fix(m.ctl_wcet_us, 1));
    /* thread CPU time includes time the host takes the vCPU away, so a worst case above the
       1 ms period under virtualization is shown in amber and explained, not hidden */
    const over = m.ctl_wcet_us > 1000;
    BL.setClass($('cWcet'), 'num' + (over ? ' warn' : ''));
    BL.setText($('cWcetNote'), over ? '(includes host vCPU stalls)' : '');
    const st = $('stressTag');
    BL.setClass(st, 'stress' + (m.stress ? ' on' : ''));
    const core = m.stress_cpu === 2 ? 'CONTROLLER CORE' : 'GATEWAY CORE';
    BL.setText(st, m.stress ? 'STRESS · ' + core : 'STRESS OFF');
    st.title = m.stress ? 'Gateway stress load running on the ' + core.toLowerCase() : '';
  }

  /* -------------------------------------------------------------------- events */
  function loadEvents() {
    fetch('/events/').then(function (r) { return r.json(); }).then(function (list) {
      list.slice(-8).forEach(function (e) { onEvent(e, false); });
      renderEvents();
    }).catch(function () { /* events endpoint optional */ });
  }
  function onEvent(e, live) {
    if (events.some(function (x) { return x.id === e.id; })) return;
    events.push({ id: e.id, kind: e.kind, detail: e.detail, at: live ? new Date() : (e.ts > 1e9 ? new Date(e.ts * 1000) : null), isNew: !!live });
    events.sort(function (a, b) { return a.id < b.id ? -1 : 1; });
    if (live) renderEvents();
  }
  function renderEvents() {
    const box = $('elist');
    if (!events.length) { box.innerHTML = '<div class="eempty">No events recorded yet.</div>'; return; }
    box.textContent = '';
    events.slice(-6).reverse().forEach(function (e) {
      const d = document.createElement('div');
      d.className = 'erow' + (e.isNew ? ' new' : '');
      e.isNew = false;
      const k = ['SAG', 'FREQ', 'OSC'].indexOf(e.kind) >= 0 ? e.kind : 'OTHER';
      d.innerHTML = '<div class="eid">' + e.id + (e.at ? '<br><span style="font-weight:500">' + BL.fmt.hms(e.at) + '</span>' : '') +
        '</div><div><span class="pill ' + k + '">' + e.kind + '</span></div><div class="edet"></div>';
      d.lastChild.textContent = e.detail;
      box.appendChild(d);
    });
  }

  /* -------------------------------------------------------------------- charts */
  function axisLabel(ctx, txt, x, y, align, color) {
    ctx.fillStyle = color || C.dim; ctx.textAlign = align || 'right'; ctx.textBaseline = 'middle';
    ctx.fillText(txt, x, y);
  }
  function timeGrid(ctx, box, bottomLabels, labelEvery) {
    ctx.font = '600 15px Inter, Segoe UI, sans-serif';
    const every = labelEvery || 10;
    for (let s = 0; s <= SPAN; s += 10) {
      const x = box.x + box.w * (1 - s / SPAN);
      ctx.strokeStyle = C.grid; ctx.lineWidth = 1;
      ctx.beginPath(); ctx.moveTo(Math.round(x) + .5, box.y); ctx.lineTo(Math.round(x) + .5, box.y + box.h); ctx.stroke();
      if (bottomLabels && s % every === 0)   /* ends aligned inward so they never meet the y labels */
        axisLabel(ctx, s === 0 ? 'now' : '−' + s + ' s', x, box.y + box.h + 16, s === 0 ? 'right' : s === SPAN ? 'left' : 'center');
    }
  }
  function hGrid(ctx, box, lo, hi, step, fmt, ymin, ymax) {
    ctx.font = '600 15px Inter, Segoe UI, sans-serif';
    for (let v = Math.ceil(lo / step - 1e-9) * step; v <= hi + 1e-9; v += step) {
      const y = box.y + box.h - (v - ymin) / (ymax - ymin) * box.h;
      ctx.strokeStyle = C.grid; ctx.lineWidth = 1;
      ctx.beginPath(); ctx.moveTo(box.x, Math.round(y) + .5); ctx.lineTo(box.x + box.w, Math.round(y) + .5); ctx.stroke();
      axisLabel(ctx, fmt(v), box.x - 8, y);
    }
  }
  function limitLine(ctx, box, v, ymin, ymax, color, label) {
    const y = box.y + box.h - (v - ymin) / (ymax - ymin) * box.h;
    ctx.save(); ctx.setLineDash([8, 6]); ctx.strokeStyle = color; ctx.lineWidth = 1.5;
    ctx.beginPath(); ctx.moveTo(box.x, y); ctx.lineTo(box.x + box.w, y); ctx.stroke(); ctx.restore();
    if (label) {   /* right end, on a backing chip, above the line (below for a lower limit) */
      ctx.font = '700 13px Inter, Segoe UI, sans-serif';
      const tw = ctx.measureText(label).width, below = arguments[7] === 'below';
      const x = box.x + box.w - tw - 8, ty = below ? y + 3 : y - 17;
      ctx.fillStyle = 'rgba(11,17,24,0.85)'; ctx.fillRect(x - 4, ty, tw + 8, 15);
      ctx.fillStyle = color; ctx.textAlign = 'left'; ctx.textBaseline = 'top'; ctx.fillText(label, x, ty + 1);
    }
  }
  function rtShade(ctx, box, vbox, now) {
    ctx.fillStyle = 'rgba(255,176,46,0.16)';
    let x0 = null;
    const spanMs = SPAN * 1000;
    for (let k = 0; k < ts.n; k++) {
      const i = ts.idx(k), on = ts.v[CH.RT][i] > 0.5;
      const x = box.x + box.w * (1 - (now - ts.t[i]) / spanMs);
      if (on && x0 === null) x0 = x;
      if ((!on || k === ts.n - 1) && x0 !== null) { ctx.fillRect(Math.max(box.x, x0), vbox.y, Math.max(2, x - x0), vbox.h); x0 = null; }
    }
  }

  function drawPower(now) {
    const f = BL.fit($('cPower')), ctx = f.ctx, w = f.w, h = f.h;
    ctx.clearRect(0, 0, w, h);
    const L = 62, R = 12, T = 8, B = 26, gap = 22;
    const essH = Math.round((h - T - B) * 0.25);
    const pBox = { x: L, y: T, w: w - L - R, h: h - T - B - essH - gap };
    const eBox = { x: L, y: pBox.y + pBox.h + gap, w: pBox.w, h: essH };
    // y range from data (eased)
    let lo = Infinity, hi = -Infinity;
    for (let k = 0; k < ts.n; k++) {
      const i = ts.idx(k); if (now - ts.t[i] > SPAN * 1000) continue;
      const v = ts.v[CH.P][i]; if (v < lo) lo = v; if (v > hi) hi = v;
    }
    if (!isFinite(lo)) { lo = 0; hi = 100; }
    const nr = BL.niceRange(Math.min(lo, hi - 20) - 3, hi + 3, 4);
    view.p.lo += (nr.lo - view.p.lo) * 0.12; view.p.hi += (nr.hi - view.p.hi) * 0.12;
    rtShade(ctx, pBox, { y: pBox.y, h: eBox.y + eBox.h - pBox.y }, now);
    timeGrid(ctx, { x: pBox.x, w: pBox.w, y: pBox.y, h: pBox.h }, false);
    hGrid(ctx, pBox, nr.lo, nr.hi, nr.step, function (v) { return Math.round(v); }, view.p.lo, view.p.hi);
    BL.trace(ctx, ts, CH.P, pBox, { now: now, span: SPAN, ymin: view.p.lo, ymax: view.p.hi },
      { color: C.cyan, width: 3, fill: 'rgba(63,184,255,0.10)' });
    // ESS lane
    timeGrid(ctx, eBox, true);
    hGrid(ctx, eBox, -40, 40, 40, function (v) { return (v > 0 ? '+' : v < 0 ? '−' : '') + Math.abs(v); }, -40, 40);
    ctx.strokeStyle = 'rgba(255,255,255,0.22)'; ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(eBox.x, eBox.y + eBox.h / 2); ctx.lineTo(eBox.x + eBox.w, eBox.y + eBox.h / 2); ctx.stroke();
    ctx.font = '700 13px Inter, Segoe UI, sans-serif'; ctx.fillStyle = C.violet; ctx.textAlign = 'left'; ctx.textBaseline = 'top';
    ctx.fillText('ESS MW', eBox.x + 6, eBox.y + 3);
    BL.trace(ctx, ts, CH.ESS, eBox, { now: now, span: SPAN, ymin: -40, ymax: 40 },
      { color: C.violet, width: 2.5, fill: 'rgba(165,139,255,0.18)', fillTo: 0 });
  }

  function drawMini(canvasId, ch, o) {
    const f = BL.fit($(canvasId)), ctx = f.ctx, w = f.w, h = f.h;
    ctx.clearRect(0, 0, w, h);
    const L = 62, R = 12, T = 8, B = 24;
    const box = { x: L, y: T, w: w - L - R, h: h - T - B };
    const r = o.range(now0);
    timeGrid(ctx, box, true, 30);
    hGrid(ctx, box, r.tlo, r.thi, r.step, o.fmt, r.lo, r.hi);
    BL.trace(ctx, ts, ch, box, { now: now0, span: SPAN, ymin: r.lo, ymax: r.hi },
      { color: o.color, width: 2.5, limits: o.trip });
    o.limits.forEach(function (l) { limitLine(ctx, box, l.v, r.lo, r.hi, l.color, l.label, l.pos); });
    return;
    BL.trace(ctx, ts, ch, box, { now: now0, span: SPAN, ymin: r.lo, ymax: r.hi },
      { color: o.color, width: 2.5, limits: o.trip });
  }
  let now0 = 0;
  const vOpts = {
    fmt: function (v) { return v.toFixed(1); }, color: C.green,
    range: function () { return { lo: 0.4, hi: 1.1, tlo: 0.4, thi: 1.1, step: 0.2 }; },
    limits: [{ v: 0.9, color: C.red, label: '0.90 pu', pos: 'below' }, { v: 1.0, color: 'rgba(255,255,255,0.18)' }],
    trip: { lo: 0.9, hi: 9, color: C.red },
  };
  const fOpts = {
    fmt: function (v) { return v.toFixed(2); }, color: C.blue,
    range: function (now) {
      let lo = 59.9, hi = 60.1;
      for (let k = 0; k < ts.n; k++) {
        const i = ts.idx(k); if (now - ts.t[i] > SPAN * 1000) continue;
        const v = ts.v[CH.F][i]; if (v < lo) lo = v; if (v > hi) hi = v;
      }
      const nr = BL.niceRange(lo - 0.01, hi + 0.01, 4);
      view.f.lo += (nr.lo - view.f.lo) * 0.12; view.f.hi += (nr.hi - view.f.hi) * 0.12;
      return { lo: view.f.lo, hi: view.f.hi, tlo: nr.lo, thi: nr.hi, step: nr.step };
    },
    limits: [{ v: 60.05, color: C.red, label: '60.05 Hz' }, { v: 59.95, color: C.red, label: '59.95 Hz', pos: 'below' }, { v: 60.0, color: 'rgba(255,255,255,0.18)' }],
    trip: { lo: 59.95, hi: 60.05, color: C.red },
  };

  function drawSpectrum() {
    const f = BL.fit($('cSpec')), ctx = f.ctx, w = f.w, h = f.h;
    ctx.clearRect(0, 0, w, h);
    const L = 44, R = 14, T = 28, B = 26;
    const box = { x: L, y: T, w: w - L - R, h: h - T - B };
    const LMIN = 0.1, LMAX = 20, LR = Math.log(LMAX / LMIN);
    const X = function (fr) { return box.x + box.w * Math.log(Math.max(fr, LMIN) / LMIN) / LR; };
    let peak = 0;
    for (let i = 0; i < 200; i++) {
      spec.disp[i] += (spec.target[i] - spec.disp[i]) * 0.3;
      if (spec.disp[i] > peak) peak = spec.disp[i];
    }
    // the scale always shows the alarm threshold, so a quiet spectrum reads as "well below it"
    const nr = BL.niceRange(0, Math.max(OSC_ALARM_MW * 1.35, peak * 1.15), 4);
    spec.ymax += (nr.hi - spec.ymax) * 0.12;
    const ymax = spec.ymax;
    const Y = function (v) { return box.y + box.h - Math.min(v, ymax) / ymax * box.h; };
    ctx.font = '600 15px Inter, Segoe UI, sans-serif';
    for (let v = 0; v <= nr.hi + 1e-9; v += nr.step) {
      const y = Y(v); if (y < box.y - 1) break;
      ctx.strokeStyle = C.grid; ctx.lineWidth = 1; ctx.beginPath(); ctx.moveTo(box.x, Math.round(y) + .5); ctx.lineTo(box.x + box.w, Math.round(y) + .5); ctx.stroke();
      axisLabel(ctx, String(Math.round(v * 10) / 10), box.x - 8, y);
    }
    [0.1, 0.2, 0.5, 1, 2, 5, 10, 20].forEach(function (fr, k, arr) {
      const x = X(fr);
      ctx.strokeStyle = C.grid; ctx.beginPath(); ctx.moveTo(Math.round(x) + .5, box.y); ctx.lineTo(Math.round(x) + .5, box.y + box.h); ctx.stroke();
      const last = k === arr.length - 1, first = k === 0;
      axisLabel(ctx, last ? fr + ' Hz' : String(fr), x, box.y + box.h + 15, last ? 'right' : first ? 'left' : 'center');
    });
    ctx.font = '700 12px Inter, Segoe UI, sans-serif'; ctx.fillStyle = C.faint; ctx.textAlign = 'right'; ctx.textBaseline = 'bottom';
    ctx.textAlign = 'left'; ctx.fillText('MW', 2, box.y - 12);

    const m = S.tel, alarm = !!(m && m.osc_alarm);
    const present = !!(m && (alarm || m.osc_amp_mw >= OSC_CLEAR_MW));
    const dom = present ? m.osc_hz : 0;
    // spectrum: filled area + outline (bins are 0.1 Hz; on a log axis a quiet spectrum
    // would otherwise be a few invisible slivers)
    ctx.beginPath(); ctx.moveTo(X(spec.f0), Y(0));
    for (let i = 0; i < 200; i++) ctx.lineTo(X(spec.f0 + i * spec.df), Y(spec.disp[i]));
    ctx.lineTo(X(spec.f0 + 199 * spec.df), Y(0)); ctx.closePath();
    ctx.fillStyle = 'rgba(77,208,225,0.18)'; ctx.fill();
    ctx.beginPath();
    for (let i = 0; i < 200; i++) { const x = X(spec.f0 + i * spec.df), y = Y(spec.disp[i]); if (i) ctx.lineTo(x, y); else ctx.moveTo(x, y); }
    ctx.strokeStyle = C.cyan; ctx.lineWidth = 1.6; ctx.stroke();
    if (dom > 0) {                     // dominant mode: highlighted bin + marker
      const i = Math.round((dom - spec.f0) / spec.df);
      if (i >= 0 && i < 200) {
        const x0 = X(dom - spec.df / 2), x1 = X(dom + spec.df / 2);
        ctx.fillStyle = alarm ? C.red : C.amber;
        ctx.fillRect(x0, Y(spec.disp[i]), Math.max(3, x1 - x0), Y(0) - Y(spec.disp[i]));
      }
      const x = X(dom), right = x > box.x + box.w - 110;
      ctx.save(); ctx.setLineDash([4, 4]); ctx.strokeStyle = alarm ? C.red : C.amber; ctx.lineWidth = 1.5;
      ctx.beginPath(); ctx.moveTo(x, box.y); ctx.lineTo(x, box.y + box.h); ctx.stroke(); ctx.restore();
      ctx.font = '700 17px Inter, Segoe UI, sans-serif';
      ctx.fillStyle = alarm ? C.red : C.amber; ctx.textAlign = right ? 'right' : 'left'; ctx.textBaseline = 'top';
      ctx.fillText(dom.toFixed(2) + ' Hz', x + (right ? -6 : 6), box.y + 2);
    }
    // alarm threshold
    const ya = Y(OSC_ALARM_MW);
    ctx.save(); ctx.setLineDash([6, 5]); ctx.strokeStyle = 'rgba(255,77,94,0.75)'; ctx.lineWidth = 1.2;
    ctx.beginPath(); ctx.moveTo(box.x, ya); ctx.lineTo(box.x + box.w, ya); ctx.stroke(); ctx.restore();
    ctx.font = '700 13px Inter, Segoe UI, sans-serif'; ctx.fillStyle = 'rgba(255,120,130,0.95)';
    ctx.textAlign = 'right'; ctx.textBaseline = 'bottom';
    ctx.fillText('alarm ' + OSC_ALARM_MW + ' MW', box.x + box.w - 4, ya - 3);
    if (m && !present) {
      ctx.font = '600 15px Inter, Segoe UI, sans-serif'; ctx.fillStyle = C.dim; ctx.textAlign = 'center'; ctx.textBaseline = 'middle';
      ctx.fillText('Largest component ' + m.osc_amp_mw.toFixed(1) + ' MW: well below the alarm threshold',
                   box.x + box.w / 2, (ya + box.y + box.h) / 2);
    }
  }

  /* ----------------------------------------------------------------- main loop */
  let lastDraw = 0;
  function frame(t) {
    requestAnimationFrame(frame);
    if (t - lastDraw < 28) return;           // ~30 fps is plenty and kind to TV browsers
    lastDraw = t;
    now0 = performance.now();
    drawPower(now0);
    drawMini('cVolt', CH.V, vOpts);
    drawMini('cFreq', CH.F, fOpts);
    drawSpectrum();
  }
  requestAnimationFrame(frame);

  setInterval(function () { BL.setText($('clock'), BL.fmt.hms(new Date())); }, 500);
  window.BallastWall = { conn: conn };     // handy for debugging in the console
})();
