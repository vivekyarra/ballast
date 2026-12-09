/* Ballast phone rack: real GPU/CPU compute driven by the fleet coordinator (docs/PROTOCOL.md, /ws/rack). */
(function () {
  'use strict';
  const $ = function (id) { return document.getElementById(id); };
  const nowCts = function () { return performance.timeOrigin + performance.now(); };

  /* ------------------------------------------------------------------- state */
  const R = {
    started: false, connected: false, label: 'RACK--', computing: false,
    filler: 0, offset: 0, step: null, lastWork: null, backend: '--', cur: null,
    queue: [], timers: new Set(), lock: null, lockMsg: '',
  };
  let ws = null, engineSend = null, mainEngine = null;

  function shortName() {
    const ua = navigator.userAgent;
    let m = ua.match(/Android[^;]*;\s*([^;)]+?)(?:\s+Build|\)|;)/);
    if (m) { const n = m[1].trim(); return n.length > 2 ? n : 'Android phone'; }
    if (/iPhone/.test(ua)) { m = ua.match(/OS (\d+)[_\d]*/); return 'iPhone' + (m ? ' iOS ' + m[1] : ''); }
    if (/iPad/.test(ua)) return 'iPad';
    if (/Xbox/.test(ua)) return /Xbox One/.test(ua) ? 'Xbox One' : /Xbox Series/.test(ua) ? 'Xbox Series X|S' : 'Xbox';
    const br = /Edg\//.test(ua) ? 'Edge' : /Firefox\//.test(ua) ? 'Firefox' : /Chrome\//.test(ua) ? 'Chrome' : /Safari\//.test(ua) ? 'Safari' : 'Browser';
    const os = /Windows/.test(ua) ? 'Windows' : /Mac OS X/.test(ua) ? 'Mac' : /Linux/.test(ua) ? 'Linux' : '';
    return (br + (os ? ' on ' + os : '')).slice(0, 31);
  }
  const NAME = shortName();
  /* ?backend=webgl2 or ?backend=js forces a compute backend (testing, or a browser whose WebGPU misbehaves) */
  const FORCE = (location.search.match(/[?&]backend=(webgpu|webgl2|js)(?:&|$)/i) || [])[1];

  /* ---------------------------------------------------------------------- UI */
  function uiState() { return !R.connected ? 'down' : R.computing ? 'busy' : R.filler > 0 ? 'filler' : 'idle'; }
  function render() {
    const s = uiState();
    BL.setClass($('screen'), 's-' + s);
    BL.setText($('label'), R.label);
    BL.setText($('state'), s === 'busy' ? 'COMPUTING' : s === 'filler' ? 'FILLER ' + Math.round(R.filler * 100) + '%' : s === 'idle' ? 'IDLE' : 'DISCONNECTED');
    BL.setText($('conn'), R.connected ? 'Connected' : (R.connecting ? 'Connecting...' : 'Disconnected'));
    BL.setText($('backend'), R.backend);
    BL.setText($('vStep'), R.step === null ? '--' : '#' + R.step);
    BL.setText($('vWork'), R.lastWork === null ? '-- ms' : R.lastWork + ' ms');
    BL.setText($('vFill'), Math.round(R.filler * 100) + '%');
    BL.setText($('vOff'), Math.round(R.offset) + ' ms');
    BL.setText($('vDev'), NAME);
    BL.setText($('vLock'), R.lockMsg);
    try { document.title = (R.label === 'RACK--' ? 'Rack' : R.label) + ' - Ballast'; } catch (e) { /* ignore */ }
  }

  /* ----------------------------------------------------------------- engine */
  function onEngine(m) {
    if (m.t === 'ready' || m.t === 'backend') {
      R.backend = m.backend === 'JS' ? 'JS (worker)' : m.backend + (mainEngine ? ' (main thread)' : '');
      render();
    } else if (m.t === 'done') {
      onWorkDone(m);
    }
  }
  function startEngine() {
    let ready = false, tmo = null;
    const fallback = function () {
      if (mainEngine || ready) return;
      clearTimeout(tmo);
      const s = document.createElement('script');
      s.src = 'js/rack-compute.js';
      s.onload = function () {
        mainEngine = new window.BLCompute.Engine(onEngine, function () { return new Promise(function (r) { setTimeout(r, 3); }); });
        engineSend = function (msg) { mainEngine.handle(msg); };
        mainEngine.handle({ cmd: 'init', force: FORCE });
      };
      document.head.appendChild(s);
    };
    try {
      const w = new Worker('js/rack-worker.js');
      w.onmessage = function (e) { if (e.data.t === 'ready') { ready = true; clearTimeout(tmo); } onEngine(e.data); };
      w.onerror = function () { w.terminate(); fallback(); };
      engineSend = function (msg) { w.postMessage(msg); };
      w.postMessage({ cmd: 'init', force: FORCE });
      tmo = setTimeout(function () { if (!ready) { w.terminate(); fallback(); } }, 9000);
    } catch (e) { fallback(); }
  }

  /* -------------------------------------------------------------- connection */
  let conn = null;
  function sendHello() {
    if (conn && conn.isOpen()) conn.send({ t: 'hello', name: NAME, caps: { webgpu: !!navigator.gpu } });
  }
  function connect() {
    conn = BL.connect('/ws/rack', {
      onstatus: function (s) {
        R.connecting = s === 'connecting';
        R.connected = false;
        if (s === 'open') { R.connected = true; R.label = 'RACK--'; R.filler = 0; R.offset = 0; sendHello(); }
        else { haltWork(); }
        render();
      },
      onmessage: onMsg,
    }, { staleMs: 8000 });
  }
  const send = function (o) { return conn && conn.send(o); };

  function onMsg(m) {
    switch (m.t) {
      case 'welcome': R.label = m.label || ('RACK-' + String(m.rack).padStart(2, '0')); break;
      case 'ping': send({ t: 'pong', sts: m.sts, cts: nowCts() }); break;
      case 'cmd':
        if (typeof m.filler === 'number') setFiller(m.filler);
        if (typeof m.offset_ms === 'number') R.offset = m.offset_ms;
        break;
      case 'step': onStep(m); break;
    }
    render();
  }

  /* ----------------------------------------------------------------- steps */
  function setFiller(f) {
    R.filler = Math.max(0, Math.min(1, f));
    if (engineSend) engineSend({ cmd: 'filler', duty: R.connected ? R.filler : 0 });
  }
  function onStep(m) {
    if (typeof m.filler === 'number' && m.filler !== R.filler) setFiller(m.filler);
    R.step = m.n;
    const delay = Math.max(0, (m.start_in_ms || 0) + R.offset);   // PROTOCOL: start_in_ms + offset_ms
    const t = setTimeout(function () { R.timers.delete(t); beginStep(m); }, delay);
    R.timers.add(t);
  }
  function beginStep(m) {
    if (!R.connected) return;
    if (R.computing) { R.queue = [m]; return; }       // a previous step overran: run the latest one right after
    runStep(m);
  }
  function runStep(m) {
    R.computing = true;
    R.cur = { n: m.n, t0: performance.now(), work: m.work_ms };
    send({ t: 'busy', n: m.n, on: true, cts: nowCts() });
    if (engineSend) engineSend({ cmd: 'work', id: m.n, ms: m.work_ms });
    else onWorkDone({ id: m.n, ms: 0 });
    const bar = $('bar').firstElementChild;
    if (bar.animate) bar.animate([{ transform: 'scaleX(0)' }, { transform: 'scaleX(1)' }], { duration: m.work_ms, fill: 'forwards' });
    render();
  }
  function onWorkDone(d) {
    if (!R.cur || d.id !== R.cur.n || d.aborted) return;
    R.lastWork = Math.round(d.ms || (performance.now() - R.cur.t0));
    const n = R.cur.n;
    R.cur = null; R.computing = false;
    send({ t: 'busy', n: n, on: false, cts: nowCts() });
    if (R.queue.length) { const q = R.queue.shift(); R.queue = []; runStep(q); }
    render();
  }
  function haltWork() {
    R.timers.forEach(clearTimeout); R.timers.clear(); R.queue = [];
    R.computing = false; R.cur = null;
    if (engineSend) engineSend({ cmd: 'stop' });
  }

  /* ----------------------------------------------------------- start / wake */
  async function acquireWake() {
    try {
      if ('wakeLock' in navigator) {
        R.lock = await navigator.wakeLock.request('screen');
        R.lock.addEventListener('release', function () { R.lock = null; render(); });
        R.lockMsg = 'Screen stays awake';
      } else { R.lockMsg = 'Turn off auto-lock to keep the screen awake'; }
    } catch (e) { R.lockMsg = 'Turn off auto-lock to keep the screen awake'; }
    render();
  }
  document.addEventListener('visibilitychange', function () {
    if (document.visibilityState === 'visible' && R.started && !R.lock) acquireWake();
  });

  $('go').addEventListener('click', function () {
    if (R.started) return;
    R.started = true;
    $('start').classList.add('hide');
    acquireWake();
    try { const f = document.documentElement.requestFullscreen; if (f) f.call(document.documentElement, { navigationUI: 'hide' }).catch(function () {}); } catch (e) { /* ignore */ }
    startEngine();      // user gesture unlocks GPU/audio contexts
    connect();
    render();
  });
  render();
})();
