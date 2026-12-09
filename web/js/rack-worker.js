/* Dedicated worker: hosts the BLCompute engine so matmul load never blocks the UI thread. */
importScripts('rack-compute.js');
const engine = new self.BLCompute.Engine(function (m) { self.postMessage(m); });
self.onmessage = function (e) { engine.handle(e.data); };
