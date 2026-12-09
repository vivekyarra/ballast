/* Minimal QR Code generator (ISO/IEC 18004): byte mode, error correction L or M, versions 1-6.
 * No dependencies. Usage:  BL.qr.draw(canvas, text, {cssScale: 4})   or   BL.qr.encode(text) -> {size, modules, version, ecl, mask}
 * Verified against OpenCV's QR decoder and the ISO 18004 Annex I Reed-Solomon vector (tools/test_qr.py). */
(function (root) {
  'use strict';

  // Per version 1..6: [EC codewords per block, number of blocks]. Total codewords per version: RAW.
  const ECC = {
    L: [null, [7, 1], [10, 1], [15, 1], [20, 1], [26, 1], [18, 2]],
    M: [null, [10, 1], [16, 1], [26, 1], [18, 2], [24, 2], [16, 4]],
  };
  const FMT = { L: 1, M: 0 };                       // 2-bit error-correction indicator
  const RAW = [0, 26, 44, 70, 100, 134, 172];
  const ALIGN = [null, [], [6, 18], [6, 22], [6, 26], [6, 30], [6, 34]];

  /* ---------------------------------------------------------- GF(256), poly 0x11D */
  const EXP = new Uint8Array(512), LOG = new Uint8Array(256);
  (function () {
    let x = 1;
    for (let i = 0; i < 255; i++) { EXP[i] = x; LOG[x] = i; x <<= 1; if (x & 0x100) x ^= 0x11D; }
    for (let i = 255; i < 512; i++) EXP[i] = EXP[i - 255];
  })();
  function gmul(a, b) { return a && b ? EXP[LOG[a] + LOG[b]] : 0; }

  /** Generator polynomial of degree deg, coefficients highest first (leading 1 included). */
  function rsGenerator(deg) {
    let g = [1];
    for (let i = 0; i < deg; i++) {
      const r = new Array(g.length + 1).fill(0);
      for (let j = 0; j < g.length; j++) { r[j] ^= g[j]; r[j + 1] ^= gmul(g[j], EXP[i]); }
      g = r;
    }
    return g;
  }
  /** Reed-Solomon remainder (the EC codewords) of data for deg EC codewords. */
  function rsRemainder(data, deg) {
    const g = rsGenerator(deg), res = new Array(deg).fill(0);
    for (let k = 0; k < data.length; k++) {
      const f = data[k] ^ res.shift();
      res.push(0);
      for (let i = 0; i < deg; i++) res[i] ^= gmul(g[i + 1], f);
    }
    return res;
  }

  /* ------------------------------------------------------------------- helpers */
  function utf8(str) {
    const out = [];
    const s = unescape(encodeURIComponent(str));
    for (let i = 0; i < s.length; i++) out.push(s.charCodeAt(i));
    return out;
  }
  function dataCapacity(v, ecl) { const e = ECC[ecl][v]; return RAW[v] - e[0] * e[1]; }
  function bit(x, i) { return ((x >>> i) & 1) !== 0; }

  /** Build the final interleaved codeword sequence (data + EC) for the given bytes, version and level. */
  function buildCodewords(bytes, v, ecl) {
    const cap = dataCapacity(v, ecl), capBits = cap * 8;
    const bits = [];
    const put = function (val, len) { for (let i = len - 1; i >= 0; i--) bits.push((val >>> i) & 1); };
    put(4, 4); put(bytes.length, 8);
    bytes.forEach(function (b) { put(b, 8); });
    put(0, Math.min(4, capBits - bits.length));
    while (bits.length % 8) bits.push(0);
    const data = [];
    for (let i = 0; i < bits.length; i += 8) {
      let b = 0; for (let j = 0; j < 8; j++) b = (b << 1) | bits[i + j];
      data.push(b);
    }
    for (let pad = 0xEC; data.length < cap; pad ^= 0xEC ^ 0x11) data.push(pad);

    const e = ECC[ecl][v], eccLen = e[0], nb = e[1];
    if (cap % nb !== 0) throw new Error('unsupported block layout');   // all v1-6 L/M layouts have equal blocks
    const blkLen = cap / nb, blocks = [], eccs = [];
    for (let b = 0; b < nb; b++) {
      const d = data.slice(b * blkLen, (b + 1) * blkLen);
      blocks.push(d); eccs.push(rsRemainder(d, eccLen));
    }
    const out = [];
    for (let i = 0; i < blkLen; i++) for (let b = 0; b < nb; b++) out.push(blocks[b][i]);
    for (let i = 0; i < eccLen; i++) for (let b = 0; b < nb; b++) out.push(eccs[b][i]);
    return out;
  }

  /* ---------------------------------------------------------------- the matrix */
  function Matrix(v) {
    this.v = v; this.size = 17 + 4 * v;
    this.m = []; this.fn = [];
    for (let y = 0; y < this.size; y++) { this.m.push(new Uint8Array(this.size)); this.fn.push(new Uint8Array(this.size)); }
  }
  Matrix.prototype.setFn = function (x, y, dark) {
    if (x < 0 || y < 0 || x >= this.size || y >= this.size) return;
    this.m[y][x] = dark ? 1 : 0; this.fn[y][x] = 1;
  };
  Matrix.prototype.drawFunctionPatterns = function () {
    const n = this.size, self = this;
    for (let i = 0; i < n; i++) { this.setFn(6, i, i % 2 === 0); this.setFn(i, 6, i % 2 === 0); }
    [[3, 3], [n - 4, 3], [3, n - 4]].forEach(function (c) {          // finder patterns with separators
      for (let dy = -4; dy <= 4; dy++) for (let dx = -4; dx <= 4; dx++) {
        const d = Math.max(Math.abs(dx), Math.abs(dy));
        self.setFn(c[0] + dx, c[1] + dy, d !== 2 && d !== 4);
      }
    });
    const pos = ALIGN[this.v], last = pos.length - 1;
    for (let i = 0; i < pos.length; i++) for (let j = 0; j < pos.length; j++) {
      if ((i === 0 && j === 0) || (i === 0 && j === last) || (i === last && j === 0)) continue;
      for (let dy = -2; dy <= 2; dy++) for (let dx = -2; dx <= 2; dx++)
        this.setFn(pos[i] + dx, pos[j] + dy, Math.max(Math.abs(dx), Math.abs(dy)) !== 1);
    }
    this.drawFormat('L', 0);          // reserve the format areas (overwritten per mask)
  };
  /** 15-bit format word: 5 data bits (EC level, mask) + BCH(15,5) remainder, XOR 0x5412. */
  function formatBits(ecl, mask) {
    const data = (FMT[ecl] << 3) | mask;
    let rem = data;
    for (let i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >>> 9) * 0x537);
    return ((data << 10) | rem) ^ 0x5412;
  }
  Matrix.prototype.drawFormat = function (ecl, mask) {
    const bits = formatBits(ecl, mask), n = this.size;
    for (let i = 0; i <= 5; i++) this.setFn(8, i, bit(bits, i));
    this.setFn(8, 7, bit(bits, 6)); this.setFn(8, 8, bit(bits, 7)); this.setFn(7, 8, bit(bits, 8));
    for (let i = 9; i < 15; i++) this.setFn(14 - i, 8, bit(bits, i));
    for (let i = 0; i < 8; i++) this.setFn(n - 1 - i, 8, bit(bits, i));
    for (let i = 8; i < 15; i++) this.setFn(8, n - 15 + i, bit(bits, i));
    this.setFn(8, n - 8, true);       // the always-dark module
  };
  Matrix.prototype.drawCodewords = function (cw) {
    const n = this.size;
    let i = 0;
    for (let right = n - 1; right >= 1; right -= 2) {
      if (right === 6) right = 5;
      for (let vert = 0; vert < n; vert++) for (let j = 0; j < 2; j++) {
        const x = right - j, upward = ((right + 1) & 2) === 0, y = upward ? n - 1 - vert : vert;
        if (!this.fn[y][x] && i < cw.length * 8) { this.m[y][x] = bit(cw[i >>> 3], 7 - (i & 7)) ? 1 : 0; i++; }
      }
    }
  };
  const MASKS = [
    function (x, y) { return (x + y) % 2 === 0; },
    function (x, y) { return y % 2 === 0; },
    function (x, y) { return x % 3 === 0; },
    function (x, y) { return (x + y) % 3 === 0; },
    function (x, y) { return (Math.floor(x / 3) + Math.floor(y / 2)) % 2 === 0; },
    function (x, y) { return (x * y) % 2 + (x * y) % 3 === 0; },
    function (x, y) { return ((x * y) % 2 + (x * y) % 3) % 2 === 0; },
    function (x, y) { return ((x + y) % 2 + (x * y) % 3) % 2 === 0; },
  ];
  Matrix.prototype.applyMask = function (mask) {
    const f = MASKS[mask];
    for (let y = 0; y < this.size; y++) for (let x = 0; x < this.size; x++)
      if (!this.fn[y][x] && f(x, y)) this.m[y][x] ^= 1;
  };
  /** Mask penalty score (ISO 18004 section 7.8.3). */
  Matrix.prototype.penalty = function () {
    const n = this.size, m = this.m;
    let p = 0, dark = 0;
    const lines = [];
    for (let a = 0; a < n; a++) {
      let row = '', col = '';
      for (let b = 0; b < n; b++) { row += m[a][b]; col += m[b][a]; dark += m[a][b]; }
      lines.push(row, col);
    }
    lines.forEach(function (s) {
      const runs = s.match(/0+|1+/g);
      runs.forEach(function (r) { if (r.length >= 5) p += 3 + (r.length - 5); });          // N1
      let k = -1; while ((k = s.indexOf('10111010000', k + 1)) >= 0) p += 40;               // N3
      k = -1; while ((k = s.indexOf('00001011101', k + 1)) >= 0) p += 40;
    });
    for (let y = 0; y < n - 1; y++) for (let x = 0; x < n - 1; x++) {                       // N2
      const c = m[y][x];
      if (c === m[y][x + 1] && c === m[y + 1][x] && c === m[y + 1][x + 1]) p += 3;
    }
    const pct = dark * 100 / (n * n);                                                       // N4
    p += Math.floor(Math.abs(pct - 50) / 5) * 10;
    return p;
  };

  /* ---------------------------------------------------------------- public API */
  /** Encode text (UTF-8, byte mode). Returns null if it does not fit version 6 at level L. */
  function encode(text, opts) {
    opts = opts || {};
    const bytes = utf8(String(text));
    const levels = opts.ecl ? [opts.ecl] : ['M', 'L'];
    for (let li = 0; li < levels.length; li++) {
      const ecl = levels[li];
      for (let v = 1; v <= 6; v++) {
        if (4 + 8 + 8 * bytes.length > dataCapacity(v, ecl) * 8) continue;
        const cw = buildCodewords(bytes, v, ecl);
        const mx = new Matrix(v);
        mx.drawFunctionPatterns();
        mx.drawCodewords(cw);
        let best = 0, bestP = Infinity;
        for (let k = 0; k < 8; k++) {
          mx.applyMask(k); mx.drawFormat(ecl, k);
          const p = mx.penalty();
          if (p < bestP) { bestP = p; best = k; }
          mx.applyMask(k);
        }
        mx.applyMask(best); mx.drawFormat(ecl, best);
        return { version: v, ecl: ecl, mask: best, size: mx.size, modules: mx.m.map(function (r) { return Array.prototype.slice.call(r); }) };
      }
    }
    return null;
  }

  /** Render to a canvas: black on white with a 4-module quiet zone. Backing store is 2x the CSS size. */
  function draw(canvas, text, o) {
    o = o || {};
    const q = encode(text, o);
    if (!q) return null;
    const quiet = 4, n = q.size + 2 * quiet;
    const css = o.cssScale || Math.max(2, Math.floor((o.px || 172) / n));   // CSS px per module
    const sc = css * 2;
    canvas.width = canvas.height = n * sc;
    canvas.style.width = canvas.style.height = (n * css) + 'px';
    const ctx = canvas.getContext('2d');
    ctx.fillStyle = '#fff'; ctx.fillRect(0, 0, canvas.width, canvas.height);
    ctx.fillStyle = '#000';
    for (let y = 0; y < q.size; y++) for (let x = 0; x < q.size; x++)
      if (q.modules[y][x]) ctx.fillRect((x + quiet) * sc, (y + quiet) * sc, sc, sc);
    return q;
  }

  const api = { encode: encode, draw: draw, _rsRemainder: rsRemainder, _formatBits: formatBits };
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
  else { root.BL = root.BL || {}; root.BL.qr = api; }
})(typeof window !== 'undefined' ? window : this);
