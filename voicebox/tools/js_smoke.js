// js_smoke — execute the page script and the worklet module the way a browser
// would at load time, against a stub DOM.  node --check catches syntax; only
// execution catches the load-order and reference bugs that have actually
// shipped in this page.  Run by tools/embed_web.py when node is available,
// and manually:  node tools/js_smoke.js

'use strict';

const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ROOT = path.resolve(__dirname, '..');

function makeEl(id) {
  const el = {
    id,
    className: '',
    textContent: '',
    value: '0',
    dataset: {},
    style: {},
    width: 560,
    height: 96,
    onclick: null,
    oninput: null,
    classList: {
      add() {}, remove() {}, toggle() {}, contains() { return false; },
    },
    addEventListener() {},
    appendChild() {},
    querySelector() { return makeEl('q'); },
    querySelectorAll() { return []; },
    getContext() {
      return new Proxy({}, { get: () => () => {}, set: () => true });
    },
  };
  return el;
}

const els = {};
const document = {
  getElementById: (id) => (els[id] = els[id] || makeEl(id)),
  createElement: () => makeEl('created'),
  querySelectorAll: () => [],
  activeElement: null,
  head: { appendChild() {} },
};

const state = {
  engine: 8, name: 'x', note: 48.0, harmonics: 0.5, timbre: 0.5, morph: 0.5,
  decay: 0.5, lpg_colour: 0.5, level: 0.1, sample_rate: 48000, engines: 24,
  attack: 0.002, env_decay: 0.2, env_sustain: 0.8, env_release: 0.25,
  cutoff_hz: 9000, resonance: 0.2, env_amt: 0,
  delay_time: 0.12, delay_fb: 0.35, delay_mix: 0,
  chorus_amt: 0, chorus_rate: 0.6,
  rev_decay: 1.5, rev_damp: 0.4, rev_mix: 0,
  midi_client: 0,
  chip: '', heap_free: 1, uptime_s: 1, slot: '', hostname: '', ip: '',
  rssi_dbm: -50,
};

async function fetch(url) {
  if (url === '/voice/engines') return { json: async () => [] };
  if (url === '/scope') return { json: async () => ({ out: [], aux: [] }) };
  return { json: async () => state };
}

const sandbox = {
  document,
  fetch,
  console,
  Math,
  Date,
  WebSocket: class { constructor() {} send() {} close() {} },
  setInterval: () => 0,
  clearInterval: () => {},
  setTimeout: () => 0,
  clearTimeout: () => {},
};

let failures = 0;
const fail = (what, e) => {
  console.error(`js_smoke: FAIL ${what}: ${e && e.stack ? e.stack.split('\n')[0] : e}`);
  failures++;
};

// 1. The page script, executed at load the way a browser would.
try {
  vm.runInNewContext(fs.readFileSync(path.join(ROOT, 'web/app.js'), 'utf8'), sandbox,
    { filename: 'app.js' });
} catch (e) {
  fail('app.js load', e);
}

// 2. The worklet/player module as a classic script, then exercise the buffer:
//    push 100 ms of 48 kHz audio, drain it at 44.1 kHz, expect samples out.
try {
  const pbox = Object.create(sandbox);
  vm.createContext(pbox);
  vm.runInContext(fs.readFileSync(path.join(ROOT, 'web/player.js'), 'utf8'), pbox,
    { filename: 'player.js' });
  const makePlayer = pbox.makePlayer;
  if (typeof makePlayer !== 'function') throw new Error('makePlayer not exported');
  const player = makePlayer(48000, 44100);
  const pcm = new Int16Array(4800 * 2);  // 100 ms of a square-ish wave
  for (let i = 0; i < 4800; i++) {
    const v = (i % 48 < 24) ? 20000 : -20000;
    pcm[2 * i] = v;
    pcm[2 * i + 1] = v >> 1;
  }
  player.push(pcm.buffer);
  player.push(pcm.buffer);  // 200 ms: past the 120 ms start gate
  const L = new Float32Array(2205);  // 50 ms at 44.1 kHz
  const R = new Float32Array(2205);
  player.fill(L, R);
  player.fill(L, R);
  const moved = L.some(v => v !== 0);
  if (!moved) throw new Error('resampler produced silence');
  if (typeof player.bufferedMs !== 'function' || !isFinite(player.bufferedMs())) {
    throw new Error('bufferedMs broken');
  }
  const empty = new Int16Array(0);
  player.push(empty.buffer);  // zero-length frame must not corrupt state
  player.fill(L, R);
} catch (e) {
  fail('player.js', e);
}

// Let pending microtasks from the page's initial fetches settle, so a rejected
// promise fails loudly instead of vanishing.
setImmediate(() => {
  process.on('unhandledRejection', (e) => fail('unhandled rejection', e));
  setTimeout(() => process.exit(failures ? 1 : 0), 50);
});
