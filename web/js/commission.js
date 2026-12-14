/* Shared commissioning-test helpers (wall + console): certificate rendering and phase text. */
(function (global) {
  'use strict';
  const BL = global.BL = global.BL || {};

  function el(tag, cls, text) {
    const e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
  }
  function pad(n) { return (n < 10 ? '0' : '') + n; }

  const FOOTER = 'Example limits; set per interconnection agreement. Grid side: real-time model (hardware-in-the-loop).';

  BL.commission = {
    FOOTER: FOOTER,

    fmtTs: function (ms) {
      const d = new Date(ms);
      if (!isFinite(d.getTime())) return '--';
      return d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' +
        pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
    },

    /** "/events/EV0002.cfg" -> "EV0002" */
    evId: function (path) {
      return String(path).split('/').pop().replace(/\.(cfg|dat)$/i, '');
    },

    /** "PHASE 3/6" (or "STARTING" for phase 0) */
    phaseLabel: function (m) {
      return m.phase > 0 ? 'PHASE ' + m.phase + '/' + (m.phases || 6) : 'STARTING';
    },

    /** Fill `box` with the certificate for a status:"done" message. */
    renderCert: function (box, doc) {
      box.textContent = '';
      if (!doc || doc.status !== 'done') { return false; }
      const pass = doc.verdict === 'PASS';
      const root = el('div', 'cert ' + (pass ? 'pass' : 'fail'));

      const head = el('div', 'cert-head');
      const left = el('div');
      left.appendChild(el('div', 'cert-kick', 'BALLAST · COMMISSIONING CERTIFICATE'));
      left.appendChild(el('h1', 'cert-title', 'Grid-interface commissioning: ' + (doc.verdict || '--')));
      const res = doc.results || [];
      const nPass = res.filter(function (r) { return r.pass === true; }).length;
      const nApp = res.filter(function (r) { return !r.na; }).length;
      left.appendChild(el('div', 'cert-ts', BL.commission.fmtTs(doc.ts) + '  ·  ' + nPass + ' of ' + nApp + ' checks passed' +
        (nApp < res.length ? '  ·  ' + (res.length - nApp) + ' N/A' : '')));
      if (doc.scope) left.appendChild(el('div', 'cert-scope', doc.scope));
      head.appendChild(left);
      head.appendChild(el('div', 'cert-verdict', doc.verdict || '--'));
      root.appendChild(head);

      const tbl = el('table', 'cert-table');
      const hr = el('tr');
      ['', 'ID', 'Check', 'Limit', 'Measured'].forEach(function (h) { hr.appendChild(el('th', null, h)); });
      const th = el('thead'); th.appendChild(hr); tbl.appendChild(th);
      const tb = el('tbody');
      res.forEach(function (r) {
        const tr = el('tr', r.na ? 'na' : r.pass ? 'ok' : 'no');
        tr.appendChild(el('td', 'mark', r.na ? '–' : r.pass ? '✓' : '✗'));
        tr.appendChild(el('td', 'cid', r.id));
        tr.appendChild(el('td', 'cname', r.name));
        tr.appendChild(el('td', 'clim', r.limit));
        tr.appendChild(el('td', 'cmeas', r.measured));
        tb.appendChild(tr);
      });
      tbl.appendChild(tb);
      root.appendChild(tbl);

      const ev = el('div', 'cert-ev');
      ev.appendChild(el('b', null, 'Evidence (IEEE C37.111 COMTRADE records)'));
      const ids = (doc.evidence || []).map(BL.commission.evId).filter(function (v, i, a) { return a.indexOf(v) === i; });
      if (!ids.length) ev.appendChild(el('span', 'evid none', 'none recorded'));
      ids.forEach(function (id) { ev.appendChild(el('span', 'evid', id)); });
      root.appendChild(ev);

      root.appendChild(el('div', 'cert-foot', FOOTER));
      box.appendChild(root);
      return true;
    },
  };
})(window);
