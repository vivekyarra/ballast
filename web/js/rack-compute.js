/*
 * Ballast rack compute engine: REAL matrix-multiply load.
 * Backends, in order of preference:  WebGPU compute shader  ->  WebGL2 fragment-shader matmul  ->  JS Float32Array matmul.
 * Loaded by rack-worker.js (importScripts) so the UI thread stays free; rack.js falls back to loading it on the
 * main thread (with short chunks) only if a Worker cannot be created.
 *
 * Engine protocol (messages in):  {cmd:'init'}  {cmd:'work', id, ms}  {cmd:'filler', duty}  {cmd:'stop'}
 *                    (messages out): {t:'ready', backend}  {t:'done', id, ms, chunks, aborted}  {t:'backend', backend}
 */
(function (root) {
  'use strict';
  const now = function () { return root.performance.now(); };
  const sleep = function (ms) { return new Promise(function (r) { setTimeout(r, ms); }); };
  const TARGET_CHUNK_MS = 10;       // each GPU submission / JS slice should take about this long

  function randomMatrix(n) {
    const a = new Float32Array(n * n);
    for (let i = 0; i < a.length; i++) a[i] = Math.random() * 2 - 1;
    return a;
  }
  /** Adapt passes-per-chunk so that a chunk takes ~TARGET_CHUNK_MS. */
  function adapt(b, elapsed) {
    if (elapsed < TARGET_CHUNK_MS * 0.5) b.passes = Math.min(b.passes * 2, 512);
    else if (elapsed > TARGET_CHUNK_MS * 2.5) b.passes = Math.max(1, b.passes >> 1);
  }

  /* ------------------------------------------------------------------ WebGPU */
  async function makeWebGPU() {
    if (!root.navigator || !root.navigator.gpu) throw new Error('no WebGPU');
    const adapter = await root.navigator.gpu.requestAdapter();
    if (!adapter) throw new Error('no adapter');
    const device = await adapter.requestDevice();
    const N = 512;
    const code = [
      '@group(0) @binding(0) var<storage, read> a: array<f32>;',
      '@group(0) @binding(1) var<storage, read> b: array<f32>;',
      '@group(0) @binding(2) var<storage, read_write> c: array<f32>;',
      '@compute @workgroup_size(8, 8)',
      'fn main(@builtin(global_invocation_id) id: vec3<u32>) {',
      '  let n = ' + N + 'u;',
      '  if (id.x >= n || id.y >= n) { return; }',
      '  var s = 0.0;',
      '  for (var k = 0u; k < n; k = k + 1u) { s = s + a[id.y * n + k] * b[k * n + id.x]; }',
      '  c[id.y * n + id.x] = s * ' + (1 / Math.sqrt(N)).toFixed(8) + ';',
      '}',
    ].join('\n');
    const module = device.createShaderModule({ code: code });
    const pipeline = device.createComputePipeline({ layout: 'auto', compute: { module: module, entryPoint: 'main' } });
    const bytes = N * N * 4, U = root.GPUBufferUsage;
    const mk = function (init) {
      const buf = device.createBuffer({ size: bytes, usage: U.STORAGE | U.COPY_DST });
      if (init) device.queue.writeBuffer(buf, 0, init);
      return buf;
    };
    const X = mk(randomMatrix(N)), Y = mk(null), B = mk(randomMatrix(N));
    const bg = function (src, dst) {
      return device.createBindGroup({ layout: pipeline.getBindGroupLayout(0),
        entries: [{ binding: 0, resource: { buffer: src } }, { binding: 1, resource: { buffer: B } }, { binding: 2, resource: { buffer: dst } }] });
    };
    const g1 = bg(X, Y), g2 = bg(Y, X);
    const wg = Math.ceil(N / 8);
    const be = { name: 'WebGPU', passes: 2,
      async chunk() {
        const t0 = now();
        const enc = device.createCommandEncoder();
        const pass = enc.beginComputePass();
        pass.setPipeline(pipeline);
        for (let i = 0; i < be.passes; i++) { pass.setBindGroup(0, i & 1 ? g2 : g1); pass.dispatchWorkgroups(wg, wg); }
        pass.end();
        device.queue.submit([enc.finish()]);
        await device.queue.onSubmittedWorkDone();
        adapt(be, now() - t0);
      } };
    await be.chunk();   // warm-up / validates the pipeline
    return be;
  }

  /* ------------------------------------------------------------------- WebGL2 */
  async function makeWebGL2() {
    const N = 128;
    let cv;
    if (typeof root.OffscreenCanvas !== 'undefined') cv = new root.OffscreenCanvas(N, N);
    else if (root.document) { cv = root.document.createElement('canvas'); cv.width = N; cv.height = N; }
    else throw new Error('no canvas');
    const gl = cv.getContext('webgl2', { antialias: false, depth: false, stencil: false, alpha: false, powerPreference: 'high-performance' });
    if (!gl) throw new Error('no webgl2');
    if (!gl.getExtension('EXT_color_buffer_float')) throw new Error('no float render targets');
    const vs = '#version 300 es\nvoid main(){ vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }';
    const fs = '#version 300 es\nprecision highp float; precision highp sampler2D;\n' +
      'uniform sampler2D uA; uniform sampler2D uB; out float o;\n' +
      'void main(){ ivec2 p = ivec2(gl_FragCoord.xy); float s = 0.0;\n' +
      ' for (int k = 0; k < ' + N + '; k++) { s += texelFetch(uA, ivec2(k, p.y), 0).r * texelFetch(uB, ivec2(p.x, k), 0).r; }\n' +
      ' o = s * ' + (1 / Math.sqrt(N)).toFixed(8) + '; }';
    const sh = function (type, src) {
      const s = gl.createShader(type); gl.shaderSource(s, src); gl.compileShader(s);
      if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) throw new Error(gl.getShaderInfoLog(s));
      return s;
    };
    const prog = gl.createProgram();
    gl.attachShader(prog, sh(gl.VERTEX_SHADER, vs)); gl.attachShader(prog, sh(gl.FRAGMENT_SHADER, fs));
    gl.linkProgram(prog);
    if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) throw new Error(gl.getProgramInfoLog(prog));
    gl.useProgram(prog);
    gl.viewport(0, 0, N, N);
    const tex = function (data) {
      const t = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, t);
      gl.texStorage2D(gl.TEXTURE_2D, 1, gl.R32F, N, N);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      if (data) gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, N, N, gl.RED, gl.FLOAT, data);
      return t;
    };
    const tA = tex(randomMatrix(N)), tC = tex(null), tB = tex(randomMatrix(N));
    const fbo = function (t) {
      const f = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, f);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, t, 0);
      return f;
    };
    const fA = fbo(tA), fC = fbo(tC);
    if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) throw new Error('float FBO incomplete');
    gl.uniform1i(gl.getUniformLocation(prog, 'uA'), 0);
    gl.uniform1i(gl.getUniformLocation(prog, 'uB'), 1);
    gl.activeTexture(gl.TEXTURE1); gl.bindTexture(gl.TEXTURE_2D, tB);
    const px = new Float32Array(1);
    const be = { name: 'WebGL2', passes: 2,
      async chunk() {
        const t0 = now();
        for (let i = 0; i < be.passes; i++) {
          const fromA = (i & 1) === 0;
          gl.activeTexture(gl.TEXTURE0); gl.bindTexture(gl.TEXTURE_2D, fromA ? tA : tC);
          gl.bindFramebuffer(gl.FRAMEBUFFER, fromA ? fC : fA);
          gl.drawArrays(gl.TRIANGLES, 0, 3);
        }
        gl.readPixels(0, 0, 1, 1, gl.RED, gl.FLOAT, px);   // forces the GPU to finish this chunk
        adapt(be, now() - t0);
        await null;
      } };
    await be.chunk();
    return be;
  }

  /* ----------------------------------------------------------------------- JS */
  async function makeJS() {
    const N = 80;
    let A = randomMatrix(N), C = new Float32Array(N * N);
    const B = randomMatrix(N), scale = 1 / Math.sqrt(N);
    function mm() {
      for (let i = 0; i < N; i++) {
        const ro = i * N;
        for (let j = 0; j < N; j++) {
          let s = 0;
          for (let k = 0; k < N; k++) s += A[ro + k] * B[k * N + j];
          C[ro + j] = s * scale;
        }
      }
      const t = A; A = C; C = t;
    }
    const be = { name: 'JS', passes: 1,
      async chunk() { const t0 = now(); while (now() - t0 < TARGET_CHUNK_MS) mm(); } };
    return be;
  }

  /* ------------------------------------------------------------------- Engine */
  function Engine(post, yielder) {
    this.post = post;
    this.yieldNow = yielder || function () { return sleep(0); };
    this.be = null; this.mode = 'idle'; this.duty = 0; this.running = false;
    this.job = null; this.chunks = 0;
  }
  Engine.prototype.init = async function (force) {
    const all = { webgpu: makeWebGPU, webgl2: makeWebGL2, js: makeJS };
    let order = [makeWebGPU, makeWebGL2, makeJS];
    if (force && all[String(force).toLowerCase()]) order = [all[String(force).toLowerCase()], makeJS];
    for (let i = 0; i < order.length; i++) {
      try {
        /* a browser can expose an API whose setup never answers (e.g. requestAdapter on some
           consoles/TVs): give each GPU backend 4 s, then move on */
        this.be = order[i] === makeJS ? await makeJS() :
          await Promise.race([order[i](), sleep(4000).then(function () { throw new Error('timeout'); })]);
        break;
      } catch (e) { /* try next backend */ }
    }
    this.post({ t: 'ready', backend: this.be.name });
  };
  Engine.prototype.handle = function (m) {
    if (m.cmd === 'init') { this.init(m.force); return; }
    if (!this.be) return;
    if (m.cmd === 'work') {
      if (this.job) this.finish(true);
      this.job = { id: m.id, t0: now(), deadline: now() + m.ms };
      this.chunks = 0; this.mode = 'work';
      this.pump();
    } else if (m.cmd === 'filler') {
      this.duty = Math.max(0, Math.min(1, m.duty || 0));
      if (this.mode !== 'work') { this.mode = this.duty > 0 ? 'filler' : 'idle'; if (this.duty > 0) this.pump(); }
    } else if (m.cmd === 'stop') {
      if (this.job) this.finish(true);
      this.duty = 0; this.mode = 'idle';
    }
  };
  Engine.prototype.finish = function (aborted) {
    const j = this.job; this.job = null;
    this.mode = this.duty > 0 ? 'filler' : 'idle';
    this.post({ t: 'done', id: j.id, ms: now() - j.t0, chunks: this.chunks, aborted: !!aborted });
  };
  Engine.prototype.pump = async function () {
    if (this.running) return;
    this.running = true;
    try {
      while (this.mode !== 'idle') {
        if (this.mode === 'work') {
          if (!this.job) { this.mode = 'idle'; break; }
          if (now() >= this.job.deadline) { this.finish(false); continue; }
          await this.be.chunk(); this.chunks++;
          await this.yieldNow();
        } else {                                  // filler: duty-cycle on a 100 ms period
          const cyc = 100, on = this.duty * cyc, t0 = now();
          while (this.mode === 'filler' && now() - t0 < on) { await this.be.chunk(); await this.yieldNow(); }
          if (this.mode === 'filler') await sleep(Math.max(1, cyc - (now() - t0)));
        }
      }
    } catch (e) {
      // GPU lost or driver error: degrade to the JS backend and keep going
      this.be = await makeJS();
      this.post({ t: 'backend', backend: this.be.name });
      this.running = false;
      if (this.mode !== 'idle') this.pump();
      return;
    }
    this.running = false;
  };

  root.BLCompute = { Engine: Engine };
})(typeof self !== 'undefined' ? self : this);
