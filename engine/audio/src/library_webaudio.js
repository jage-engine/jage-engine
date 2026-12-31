// The Web Audio side of device_webaudio.cpp (manual 30, "Devices"): an AudioWorkletProcessor that reads the module's shared ring.
addToLibrary({
  $jageAudio: { contexts: {}, next: 1, gestures: ['pointerdown', 'pointerup', 'keydown'] },
  jage_webaudio_available__proxy: 'sync',
  jage_webaudio_available: () => typeof AudioContext == 'function' && typeof AudioWorkletNode == 'function' ? 1 : 0,
  jage_webaudio_open__proxy: 'sync',
  jage_webaudio_open__deps: ['$jageAudio'],
  jage_webaudio_open: (rate, channels, ring, capacity, header) => {
    var ctx;
    try { ctx = new AudioContext({ sampleRate: rate, latencyHint: 'interactive' }); } catch (e) { return 0; }
    var id = jageAudio.next++;
    jageAudio.contexts[id] = { ctx: ctx, node: null, ring: ring, header: header };
    var source = 'class JageOutput extends AudioWorkletProcessor {' +
      'constructor(o) { super(); var d = o.processorOptions; this.f = new Float32Array(d.memory); this.u = new Uint32Array(d.memory);' +
      ' this.ring = d.ring >> 2; this.cap = d.cap; this.ch = d.ch; this.h = d.header >> 2; }' +
      'process(inputs, outputs) { var out = outputs[0], n = out[0].length, u = this.u, h = this.h;' +
      ' var w = Atomics.load(u, h), r = Atomics.load(u, h + 1), have = (w - r) >>> 0, take = Math.min(n, have);' +
      ' for (var i = 0; i < take; ++i) { var at = this.ring + (((r + i) & (this.cap - 1)) * this.ch);' +
      '  for (var c = 0; c < out.length; ++c) out[c][i] = this.f[at + Math.min(c, this.ch - 1)]; }' +
      ' for (var c = 0; c < out.length; ++c) out[c].fill(0, take);' +
      ' Atomics.store(u, h + 1, (r + take) >>> 0); Atomics.add(u, h + 3, take); if (take < n && Atomics.load(u, h + 4)) Atomics.add(u, h + 2, 1);' +
      ' return true; } }' +
      'registerProcessor("jage-output", JageOutput);';
    var url = URL.createObjectURL(new Blob([source], { type: 'text/javascript' }));
    var status = (v) => Atomics.store(HEAP32, (header >> 2) + 5, v);
    ctx.audioWorklet.addModule(url).then(() => {
      if (!jageAudio.contexts[id]) return;
      var node = new AudioWorkletNode(ctx, 'jage-output', { numberOfInputs: 0, outputChannelCount: [channels],
        processorOptions: { memory: wasmMemory.buffer, ring: ring, cap: capacity, ch: channels, header: header } });
      node.connect(ctx.destination);
      jageAudio.contexts[id].node = node;
      // Closing rejects a pending resume. A suspended context retries on the next gesture.
      var resume = () => { if (ctx.state == 'suspended') ctx.resume().catch(() => {}); };
      jageAudio.contexts[id].resume = resume;
      for (const gesture of jageAudio.gestures) document.addEventListener(gesture, resume, true);
      resume();
      status(ctx.sampleRate);
    }).catch(() => {
      if (jageAudio.contexts[id]) status(-1);
    }).finally(() => URL.revokeObjectURL(url));
    return id;
  },
  jage_webaudio_state__proxy: 'sync',
  jage_webaudio_state__deps: ['$jageAudio'],
  jage_webaudio_state: (id) => {
    var c = jageAudio.contexts[id];
    return !c ? -1 : c.ctx.state == 'running' ? 1 : 0;
  },
  jage_webaudio_close__proxy: 'sync',
  jage_webaudio_close__deps: ['$jageAudio', 'free'],
  jage_webaudio_close: (id) => {
    var c = jageAudio.contexts[id];
    if (!c) return;
    if (c.resume) {
      for (const gesture of jageAudio.gestures) document.removeEventListener(gesture, c.resume, true);
    }
    if (c.node) c.node.disconnect();
    delete jageAudio.contexts[id];
    c.ctx.close().then(() => {
      _free(c.ring);
      _free(c.header);
    });
  },
});
