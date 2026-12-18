// voicebox panel.  Two polls: /scope at 120 ms for the moving waveform,
// /voice/state + /status at 500 ms for everything else.  Knobs push their
// value (debounced) as /voice/params queries — the same endpoints an agent
// would call, nothing is browser-only.
(function () {
  const get = id => document.getElementById(id);
  let engine = -1;
  let pushing = null;
  let ws = null;       // declared early: the initial scope() call runs before the listen section
  let mws = null;      // midi control socket ("midi" role on the same :81 endpoint)
  let bufferedMs = 0;  // player buffer depth, reported by the worklet

  // --- engine grid -----------------------------------------------------------
  fetch('/voice/engines').then(r => r.json()).then(list => {
    const wrap = get('engines');
    list.forEach(e => {
      const b = document.createElement('button');
      b.textContent = e.id + ' ' + e.name;
      b.dataset.id = e.id;
      b.onclick = () => {
        engine = e.id;
        fetch('/voice/params?engine=' + e.id).then(refresh).catch(() => {});
      };
      wrap.appendChild(b);
    });
    refresh();
  }).catch(() => {});

  // --- knobs -----------------------------------------------------------------
  // Sliders push only their own argument, so moving one knob never fights the
  // state poll over the other knobs.
  function wireKnob(id, digits) {
    const el = get(id);
    const out = get(id + 'Now');
    el.addEventListener('input', () => {
      out.textContent = parseFloat(el.value).toFixed(digits);
      clearTimeout(pushing);
      pushing = setTimeout(() => {
        fetch('/voice/params?' + id + '=' + el.value).catch(() => {});
      }, 120);
    });
  }
  wireKnob('note', 1);
  wireKnob('harmonics', 2);
  wireKnob('timbre', 2);
  wireKnob('morph', 2);
  wireKnob('decay', 2);
  wireKnob('lpg', 2);
  // Envelope + filter: seconds and Hz, so the readouts carry real units.
  wireKnob('attack', 3);
  wireKnob('env_decay', 2);
  wireKnob('env_sustain', 2);
  wireKnob('env_release', 2);
  wireKnob('cutoff', 0);
  wireKnob('resonance', 2);
  wireKnob('env_amt', 2);
  // Delay, chorus, reverb.
  wireKnob('delay_time', 3);
  wireKnob('delay_fb', 2);
  wireKnob('delay_mix', 2);
  wireKnob('chorus_amt', 2);
  wireKnob('chorus_rate', 2);
  wireKnob('rev_decay', 1);
  wireKnob('rev_damp', 2);
  wireKnob('rev_mix', 2);

  get('trigger').onclick = () => fetch('/voice/trigger').catch(() => {});

  // --- state -----------------------------------------------------------------
  async function refresh() {
    try {
      const s = await (await fetch('/voice/state')).json();
      engine = s.engine;
      // Readouts always follow the board; a slider only moves when the user
      // is not holding it, so a poll never fights a drag.
      const follow = (id, value, text, digits) => {
        if (document.activeElement !== get(id)) {
          get(id).value = value;
        }
        get(id + 'Now').textContent = text.toFixed(digits);
      };
      follow('note', s.note, s.note, 1);
      follow('harmonics', s.harmonics, s.harmonics, 2);
      follow('timbre', s.timbre, s.timbre, 2);
      follow('morph', s.morph, s.morph, 2);
      follow('decay', s.decay, s.decay, 2);
      follow('lpg', s.lpg_colour, s.lpg_colour, 2);
      follow('attack', s.attack, s.attack, 3);
      follow('env_decay', s.env_decay, s.env_decay, 2);
      follow('env_sustain', s.env_sustain, s.env_sustain, 2);
      follow('env_release', s.env_release, s.env_release, 2);
      follow('cutoff', s.cutoff_hz, s.cutoff_hz, 0);
      follow('resonance', s.resonance, s.resonance, 2);
      follow('env_amt', s.env_amt, s.env_amt, 2);
      follow('delay_time', s.delay_time, s.delay_time, 3);
      follow('delay_fb', s.delay_fb, s.delay_fb, 2);
      follow('delay_mix', s.delay_mix, s.delay_mix, 2);
      follow('chorus_amt', s.chorus_amt, s.chorus_amt, 2);
      follow('chorus_rate', s.chorus_rate, s.chorus_rate, 2);
      follow('rev_decay', s.rev_decay, s.rev_decay, 1);
      follow('rev_damp', s.rev_damp, s.rev_damp, 2);
      follow('rev_mix', s.rev_mix, s.rev_mix, 2);
      get('level').textContent = s.level.toFixed(2);
      if (mws) {
        // keep the bridge's own status; a relay shows through midi_client
      } else {
        get('midiState').textContent = s.midi_client ? 'relay' : 'off';
      }
      if (ws) {
        listenState.textContent = 'on ' + Math.round(bufferedMs) + 'ms';
      }
      document.querySelectorAll('#engines button').forEach(b =>
        b.classList.toggle('on', Number(b.dataset.id) === engine));
    } catch (e) { /* board busy; the next poll recovers */ }
  }

  async function board() {
    try {
      const t = await (await fetch('/status')).json();
      get('link').textContent = t.ip ? 'reachable' : 'offline';
      get('live').className = 'dot' + (t.ip ? ' live' : '');
      get('ip').textContent = t.ip || '\u2014';
      get('rssi').textContent = t.rssi_dbm + ' dBm';
      get('heap').textContent = (t.heap_free / 1024).toFixed(1) + ' KiB';
      get('up').textContent = t.uptime_s + ' s';
      get('slot').textContent = t.slot;
      get('rate').textContent = (t.sample_rate / 1000) + ' kHz';
    } catch (e) {
      get('link').textContent = 'lost';
      get('live').className = 'dot';
    }
  }

  // --- scope -----------------------------------------------------------------
  const cv = get('scope'), ctx = cv.getContext('2d');
  function band(data, colour) {
    ctx.strokeStyle = colour;
    ctx.lineWidth = 1;
    const pairs = data.length / 2;
    for (let j = 0; j < pairs; j++) {
      const x = j * (cv.width / pairs);
      const lo = data[2 * j], hi = data[2 * j + 1];
      ctx.beginPath();
      ctx.moveTo(x, cv.height / 2 - lo * (cv.height / 2 - 2));
      ctx.lineTo(x, cv.height / 2 - hi * (cv.height / 2 - 2));
      ctx.stroke();
    }
  }
  let lastScope = 0;
  async function scope() {
    // While listening, the ScriptProcessor callback competes for the main
    // thread — drop the redraw rate instead of glitching the audio.
    if (ws && Date.now() - lastScope < 600) return;
    lastScope = Date.now();
    try {
      const s = await (await fetch('/scope')).json();
      ctx.clearRect(0, 0, cv.width, cv.height);
      ctx.strokeStyle = '#1f2b38';
      ctx.beginPath();
      ctx.moveTo(0, cv.height / 2);
      ctx.lineTo(cv.width, cv.height / 2);
      ctx.stroke();
      band(s.out, '#38bdf8');
      band(s.aux, '#4ade80');
    } catch (e) { /* next poll recovers */ }
  }

  refresh();
  board();
  scope();
  setInterval(refresh, 500);
  setInterval(board, 1000);
  setInterval(scope, 120);

  // --- listen: WebSocket PCM -> the browser's speakers -----------------------
  // AudioWorklet where the browser has it (player.js registers the processor);
  // ScriptProcessorNode otherwise (older Safari has AudioContext but no
  // audioWorklet).  Both paths feed the same player module, which resamples
  // the board's 48 kHz stream to whatever rate the context actually runs at
  // and keeps an ~80 ms jitter buffer.

  let actx = null;
  let node = null;
  let sink = null;  // { push(arrayBuffer) } — receives the PCM frames
  const listenBtn = get('listen');
  const listenState = get('listenState');

  function listenStop(state) {
    if (ws) { ws.onclose = null; ws.close(); ws = null; }
    if (node) { node.disconnect(); node = null; }
    listenBtn.classList.remove('on');
    listenState.textContent = state || 'off';
  }

  // Load /player.js once as a classic script, for the fallback path.
  function loadPlayerScript() {
    if (window.makePlayer) { return Promise.resolve(); }
    return new Promise((resolve, reject) => {
      const s = document.createElement('script');
      s.src = '/player.js';
      s.onload = resolve;
      s.onerror = () => reject(new Error('cannot load /player.js'));
      document.head.appendChild(s);
    });
  }

  listenBtn.onclick = async () => {
    if (ws) { listenStop(); return; }
    try {
      listenState.textContent = 'conn';
      // Native device rate: the player resamples 48 kHz -> ctx rate.  Forcing
      // 48 kHz here makes Chrome renegotiate the output device and stalls
      // startup for seconds.
      actx = actx || new AudioContext();
      await actx.resume();

      if (actx.audioWorklet) {
        await actx.audioWorklet.addModule('/player.js');
        node = new AudioWorkletNode(actx, 'pcm-player', { outputChannelCount: [2] });
        node.port.onmessage = e => { bufferedMs = e.data; };
        node.connect(actx.destination);
        sink = { push: ab => node.port.postMessage(ab, [ab]) };
      } else {
        console.warn('listen: no AudioWorklet — using ScriptProcessorNode');
        await loadPlayerScript();
        const player = window.makePlayer(48000, actx.sampleRate);
        node = actx.createScriptProcessor(2048, 1, 2);
        node.onaudioprocess = e => player.fill(e.outputBuffer.getChannelData(0),
                                              e.outputBuffer.getChannelData(1));
        // Some browsers never run a processor with no input: feed it silence.
        const drive = actx.createBufferSource();
        drive.buffer = actx.createBuffer(1, actx.sampleRate * 0.01 | 0, actx.sampleRate);
        drive.loop = true;
        drive.connect(node);
        drive.start();
        node.connect(actx.destination);
        sink = player;
        setInterval(() => { bufferedMs = player.bufferedMs(); }, 500);
      }

      ws = new WebSocket('ws://' + location.hostname + ':81/ws');
      ws.binaryType = 'arraybuffer';
      // The board only streams once the player signals readiness — otherwise
      // audio would pile up while the player is still loading.
      ws.onopen = () => { ws.send('ready'); listenBtn.classList.add('on'); listenState.textContent = 'on'; };
      ws.onmessage = e => sink.push(e.data);
      ws.onclose = () => listenStop('off');
      ws.onerror = () => listenStop('err');
    } catch (e) {
      console.error('listen:', e);
      listenStop('err');  // keep the error visible; do not overwrite with 'off'
    }
  };

  // --- midi bridge ------------------------------------------------------------
  // Web MIDI is a secure-context API; over http://<ip> the browser hides it,
  // and tools/midi_relay.py on the Mac is the always-works path.  Where the
  // browser does allow it (localhost, https, or a flagged trusted origin),
  // this button bridges every connected input straight to the board.

  const midiBtn = get('midi');
  const midiState = get('midiState');

  function midiSend(data) {
    if (mws && mws.readyState === 1 && data && data.length >= 2) {
      mws.send(new Uint8Array([data[0] & 0xf0, data[1], data[2] || 0]));
    }
  }

  midiBtn.onclick = async () => {
    if (mws) {
      mws.onclose = null;
      mws.close();
      mws = null;
      midiBtn.classList.remove('on');
      midiState.textContent = 'off';
      return;
    }
    if (typeof navigator === 'undefined' || !navigator.requestMIDIAccess) {
      midiState.textContent = 'no web midi';
      return;
    }
    try {
      const access = await navigator.requestMIDIAccess();
      const inputs = [];
      access.inputs.forEach(inp => inputs.push(inp));
      if (!inputs.length) {
        midiState.textContent = 'no inputs';
        return;
      }
      mws = new WebSocket('ws://' + location.hostname + ':81/ws');
      mws.binaryType = 'arraybuffer';
      mws.onopen = () => {
        mws.send('midi');
        midiBtn.classList.add('on');
        midiState.textContent = inputs.length + ' in';
        inputs.forEach(inp => { inp.onmidimessage = m => midiSend(m.data); });
      };
      mws.onclose = () => {
        mws = null;
        midiBtn.classList.remove('on');
        midiState.textContent = 'off';
        inputs.forEach(inp => { inp.onmidimessage = null; });
      };
      mws.onerror = () => midiState.textContent = 'err';
    } catch (e) {
      mws = null;
      midiState.textContent = 'denied';
    }
  };
})();
