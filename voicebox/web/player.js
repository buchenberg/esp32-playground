// voicebox PCM player — one jitter buffer, used in two ways:
//
//   as an AudioWorklet:  addModule('/player.js') + class PcmPlayer
//   as a classic script: window.makePlayer(48000, ctx.sampleRate) for the
//                        ScriptProcessorNode fallback in browsers without
//                        AudioWorklet (older Safari).
//
// The board sends 48 kHz interleaved int16 stereo.  The context is created at
// the output device's native rate (forcing 48 kHz makes Chrome renegotiate
// the device, which stalls startup for seconds), so the reader resamples by
// linear interpolation while draining the buffer.
//
// Buffer policy: start after 120 ms is queued; if more than 1 s piles up
// (backgrounded tab, slow client), resync to 200 ms so latency can never
// creep — but a normal WiFi hiccup of a few hundred ms is absorbed, not
// dropped.  bufferedMs() reports the current depth for the page readout.
(function (root) {
  'use strict';

  function makePlayer(streamRate, playRate) {
    var CAP = Math.ceil(streamRate * 2);            // 2 s of frames
    var ring = new Float32Array(CAP * 2);           // interleaved L/R
    var aw = 0;                                     // frames ever written
    var ar = 0;                                     // float frames ever read
    var playing = false;
    var step = streamRate / playRate;               // input frames per output frame

    function push(arrayBuffer) {
      var s = new Int16Array(arrayBuffer);
      for (var i = 0; i + 1 < s.length; i += 2) {
        var p = (aw % CAP) * 2;
        ring[p] = s[i] / 32768;
        ring[p + 1] = s[i + 1] / 32768;
        aw++;
      }
      if (aw - ar > streamRate) {                   // truly stalled: resync
        ar = aw - streamRate * 0.2;
        playing = false;
      }
    }

    function fill(L, R) {
      if (!playing) {
        if (aw - ar < streamRate * 0.12) {
          L.fill(0);
          if (R !== L) R.fill(0);
          return;
        }
        playing = true;
      }
      for (var i = 0; i < L.length; i++) {
        if (aw - ar < 2) {                          // underrun: silence, resync
          playing = false;
          ar = aw;
          L.fill(0, i);
          if (R !== L) R.fill(0, i);
          return;
        }
        var f0 = Math.floor(ar);
        var fr = ar - f0;
        var p0 = (f0 % CAP) * 2;
        var p1 = ((f0 + 1) % CAP) * 2;
        L[i] = ring[p0] + fr * (ring[p1] - ring[p0]);
        R[i] = ring[p0 + 1] + fr * (ring[p1 + 1] - ring[p0 + 1]);
        ar += step;
      }
    }

    function bufferedMs() {
      return Math.max(0, (aw - ar) / streamRate * 1000);
    }

    return { push: push, fill: fill, bufferedMs: bufferedMs };
  }

  if (typeof AudioWorkletProcessor !== 'undefined') {
    // AudioWorklet context: register the processor.
    class PcmPlayer extends AudioWorkletProcessor {
      constructor() {
        super();
        this.player = makePlayer(48000, sampleRate);
        this.port.onmessage = (e) => this.player.push(e.data);
        this.lastReport = 0;
      }
      process(inputs, outputs) {
        var ch = outputs[0];
        this.player.fill(ch[0], ch[1] || ch[0]);
        var now = currentTime * 1000;
        if (now - this.lastReport > 500) {
          this.lastReport = now;
          this.port.postMessage(this.player.bufferedMs());
        }
        return true;
      }
    }
    registerProcessor('pcm-player', PcmPlayer);
  } else if (typeof root !== 'undefined') {
    // Classic script: hand the same buffer to the fallback path.
    root.makePlayer = makePlayer;
  }
})(this);
