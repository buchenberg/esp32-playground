// lfo_lab.h — the simulator-only page served at /sim/lfo (see host.cpp).
//
// The LFO lab.  The eight neuron states of a liquid network arrive at 50 Hz
// from /sim/lnn/stream, are drawn as a scope, and are offered to a small Web
// Audio synthesizer as modulation sources and as gates.  It exists to answer
// "what is this bank like as a set of LFOs?" by ear and by eye, not by numbers.
#pragma once

static const char kLfoLabHtml[] = R"HTML(<!doctype html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>agent hands · LFO lab</title>
<style>
:root{--bg:#0b0f14;--fg:#c9d4e3;--dim:#5b6b80;--edge:#1f2b38;--accent:#38bdf8;--on:#4ade80}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:13px/1.45 ui-monospace,SFMono-Regular,Menlo,monospace;padding:18px}
h1{font-size:12px;letter-spacing:.2em;text-transform:uppercase;color:var(--dim);margin:0 0 14px;font-weight:600}
h1 span{float:right;letter-spacing:0;text-transform:none}
.row{display:flex;gap:14px;flex-wrap:wrap;align-items:flex-start}
.panel{border:1px solid var(--edge);border-radius:10px;padding:12px 14px;background:#0d1319;min-width:250px}
h2{font-size:10px;letter-spacing:.16em;text-transform:uppercase;color:var(--dim);margin:0 0 10px;font-weight:600}
canvas{display:block;background:#080d12;border:1px solid var(--edge);border-radius:6px;width:100%}
.ctl{display:flex;align-items:center;gap:8px;margin:6px 0}
.ctl label{color:var(--dim);width:64px;flex:none}
.ctl input[type=range]{flex:1;accent-color:var(--accent);min-width:60px}
.mono{font-variant-numeric:tabular-nums;color:var(--accent);min-width:56px;text-align:right}
button,select{background:#111a22;color:var(--fg);border:1px solid var(--edge);border-radius:6px;padding:4px 9px;font:inherit;cursor:pointer}
button.on{color:#08111a;background:var(--accent);border-color:var(--accent)}
button.live{color:#08111a;background:var(--on);border-color:var(--on)}
a{color:var(--accent)}
.gates{display:flex;gap:10px;flex-wrap:wrap;margin-top:6px}
.gate{display:flex;align-items:center;gap:5px;font-size:11px;color:var(--dim)}
.gate i{display:inline-block;width:8px;height:8px;border-radius:50%;background:#1b2531}
.gate i.hit{background:var(--on);box-shadow:0 0 8px rgba(74,222,128,.9)}
.hint{color:var(--dim);font-size:11px;margin:8px 0 0}
#stat{min-width:0;white-space:nowrap}
</style></head>
<body>
<h1>agent hands &middot; lfo lab <span><a href="/">main page</a></span></h1>
<div class="row">
  <section class="panel" style="flex:2;min-width:560px">
    <h2>scope &middot; eight neuron states at 50 Hz &middot; grey lane is the input</h2>
    <canvas id="scope" width="900" height="400"></canvas>
    <div class="ctl"><label>window</label>
      <select id="win"><option value="250">5 s</option><option value="1000" selected>20 s</option><option value="3000">60 s</option></select>
      <label>network</label>
      <select id="src"><option value="hp" selected>hand-picked</option><option value="tr">trained</option></select>
      <span class="mono" id="stat">&mdash;</span></div>
  </section>
  <section class="panel" style="flex:1">
    <h2>drive</h2>
    <div class="ctl"><button data-mode="auto" class="on">auto 0.15 Hz</button><button data-mode="manual">manual</button><button data-mode="sine">sine</button></div>
    <div class="ctl"><label>level</label><input type="range" id="lvl" min="0" max="100" value="50"><span class="mono" id="lvlV">0.00</span></div>
    <div class="ctl"><label>sine Hz</label><input type="range" id="hz" min="5" max="1000" value="15"><span class="mono" id="hzV">0.15</span></div>
    <div class="ctl"><button id="kick">kick the bank</button><button id="pause">pause</button></div>
    <p class="hint"><b>kick</b>: a 150 ms pulse at +1, then back to zero, with the input held at zero. The bank answers with its own dynamics: fast neurons flinch, slow ones ring.</p>
  </section>
</div>
<div class="row" style="margin-top:14px">
  <section class="panel" style="flex:1;min-width:300px">
    <h2>synth &middot; three saws through a low-pass</h2>
    <div class="ctl"><button id="audio">start audio</button></div>
    <div class="ctl"><label>pitch</label><input type="range" id="pitch" min="55" max="440" value="110"><span class="mono" id="pitchV">110 Hz</span></div>
    <div class="ctl"><label>level</label><input type="range" id="vol" min="0" max="100" value="35"><span class="mono" id="volV">35%</span></div>
    <div id="maps"></div>
    <p class="hint">each row: target &larr; source neuron, and how far it pushes it. Values arrive at 50 Hz and are smoothed over 20 ms.</p>
  </section>
  <section class="panel" style="flex:1;min-width:300px">
    <h2>gates &middot; upward crossing of a threshold</h2>
    <div class="ctl"><label>threshold</label><input type="range" id="thr" min="-100" max="100" value="30"><span class="mono" id="thrV">0.30</span></div>
    <div class="ctl"><label>level</label><input type="range" id="gvol" min="0" max="100" value="50"><span class="mono" id="gvolV">50%</span></div>
    <div class="gates" id="gates"></div>
    <p class="hint">a lane that crosses upward fires one percussive note. Lanes are pitched up a pentatonic scale, so fast neurons ornament and slow ones carry the pulse.</p>
  </section>
</div>
<script>
const N = 8, $ = id => document.getElementById(id);
const PENTA = [0, 3, 5, 7, 10, 12, 15, 17];
const clamp = (v, lo, hi) => Math.max(lo, Math.min(hi, v));
let cap = 1000, source = 'hp', lastSteps = -1, thr = 0.3, paused = false, mode = 'auto', input = 0;
let ctx = null, master = null, filt = null, amp = null, oscs = [], live = false;
const hist = Array.from({ length: N }, () => []), histIn = [];
const val = new Array(N).fill(0), tauNow = new Array(N).fill(0), tauBase = new Array(N).fill(0);
const above = new Array(N).fill(false), hit = new Array(N).fill(0), armed = new Array(N).fill(true);

// --- stream: one frame per tick ----------------------------------------------
const es = new EventSource('/sim/lnn/stream');
es.onmessage = e => {
  const st = JSON.parse(e.data);
  if (st.steps === lastSteps) return;
  lastSteps = st.steps;
  const net = st[source];
  for (let i = 0; i < N; i++) {
    val[i] = net.s[i]; tauNow[i] = net.tauEff[i]; tauBase[i] = net.tau[i];
    hist[i].push(val[i]); if (hist[i].length > cap) hist[i].shift();
    const up = val[i] >= thr;
    if (up && !above[i]) fire(i);
    above[i] = up;
  }
  input = st.u; histIn.push(input); if (histIn.length > cap) histIn.shift();
  mode = st.mode; paused = !!st.paused;
  $('stat').textContent = 'tick ' + st.steps + ' \u00b7 ' + st.mode + (paused ? ' \u00b7 paused' : '');
  document.querySelectorAll('[data-mode]').forEach(b => b.classList.toggle('on', b.dataset.mode === mode));
  $('pause').textContent = paused ? 'resume' : 'pause';
  applyAudio();
};

// --- drive: the firmware's own routes ----------------------------------------
document.querySelectorAll('[data-mode]').forEach(b => b.onclick = () => fetch('/ui/stimulus?mode=' + b.dataset.mode));
$('lvl').oninput = e => { $('lvlV').textContent = ((e.target.value - 50) / 50).toFixed(2); fetch('/ui/stimulus?value=' + e.target.value); };
$('hz').oninput = e => { const hz = e.target.value / 100; $('hzV').textContent = hz.toFixed(2); fetch('/ui/stimulus?mode=sine&hz=' + hz); };
$('pause').onclick = () => fetch('/ui/lnn/pause?on=' + (paused ? 0 : 1));
$('kick').onclick = () => { fetch('/ui/stimulus?value=100'); setTimeout(() => fetch('/ui/stimulus?value=50'), 150); };
$('win').onchange = e => { cap = +e.target.value; trim(); };
$('src').onchange = e => { source = e.target.value; lastSteps = -1; trim(); };
function trim() { [histIn].concat(hist).forEach(a => { if (a.length > cap) a.splice(0, a.length - cap); }); }

// --- gates -------------------------------------------------------------------
const gateBox = $('gates');
for (let i = 0; i < N; i++) {
  const l = document.createElement('label'); l.className = 'gate';
  l.innerHTML = '<input type="checkbox" checked> n' + i + ' <i id="led' + i + '"></i>';
  l.querySelector('input').onchange = e => { armed[i] = e.target.checked; };
  gateBox.appendChild(l);
}
$('thr').oninput = e => { thr = e.target.value / 100; $('thrV').textContent = thr.toFixed(2); };
$('gvol').oninput = e => { $('gvolV').textContent = e.target.value + '%'; };

function fire(i) {
  hit[i] = performance.now();
  if (!live || !armed[i]) return;
  const t = ctx.currentTime, f = ($('pitch').value / 2) * Math.pow(2, PENTA[i] / 12);
  const o = ctx.createOscillator(), g = ctx.createGain();
  o.type = 'triangle';
  o.frequency.setValueAtTime(f * 2.5, t);
  o.frequency.exponentialRampToValueAtTime(f, t + 0.06);
  g.gain.setValueAtTime(0.0001, t);
  g.gain.exponentialRampToValueAtTime(0.5 * $('gvol').value / 100, t + 0.006);
  g.gain.exponentialRampToValueAtTime(0.0001, t + 0.45);
  o.connect(g); g.connect(master);
  o.start(t); o.stop(t + 0.5);
}

// --- audio -------------------------------------------------------------------
const sources = [['none', () => 0]]
  .concat(Array.from({ length: N }, (_, i) => ['n' + i, () => val[i]]), [['u', () => input]]);
const targets = [
  { name: 'cutoff', unit: 'oct', max: 300, depth: 150, src: 8,
    apply: (v, t) => filt.frequency.setTargetAtTime(clamp(55 * Math.pow(2, 4.5 + v * t.depth / 100), 40, 12000), ctx.currentTime, 0.02) },
  { name: 'detune', unit: 'ct', max: 100, depth: 25, src: 1,
    apply: (v, t) => oscs.forEach((o, i) => o.detune.setTargetAtTime((i - 1) * 7 + v * t.depth, ctx.currentTime, 0.02)) },
  { name: 'volume', unit: '%', max: 100, depth: 60, src: 5,
    apply: (v, t) => amp.gain.setTargetAtTime(clamp(1 + v * t.depth / 100, 0, 1), ctx.currentTime, 0.02) },
];
const mapBox = $('maps');
targets.forEach(t => {
  const row = document.createElement('div'); row.className = 'ctl';
  const lab = document.createElement('label'); lab.textContent = t.name;
  const sel = document.createElement('select');
  sources.forEach(([name], i) => { const o = document.createElement('option'); o.value = i; o.textContent = name; if (i === t.src) o.selected = true; sel.appendChild(o); });
  sel.onchange = e => { t.src = +e.target.value; };
  const rng = document.createElement('input'); rng.type = 'range'; rng.min = 0; rng.max = t.max; rng.value = t.depth;
  const sp = document.createElement('span'); sp.className = 'mono'; sp.textContent = t.depth + ' ' + t.unit;
  rng.oninput = e => { t.depth = +e.target.value; sp.textContent = t.depth + ' ' + t.unit; };
  row.append(lab, sel, rng, sp); mapBox.appendChild(row);
});
function applyAudio() { if (live) targets.forEach(t => t.apply(sources[t.src][1](), t)); }

$('audio').onclick = () => {
  if (!ctx) {
    ctx = new (window.AudioContext || window.webkitAudioContext)();
    master = ctx.createGain(); master.gain.value = 0; master.connect(ctx.destination);
    filt = ctx.createBiquadFilter(); filt.type = 'lowpass'; filt.Q.value = 8; filt.frequency.value = 800;
    amp = ctx.createGain(); amp.gain.value = 0.6;
    filt.connect(amp); amp.connect(master);
    for (let i = 0; i < 3; i++) {
      const o = ctx.createOscillator(); o.type = 'sawtooth'; o.frequency.value = $('pitch').value; o.detune.value = (i - 1) * 7;
      o.connect(filt); o.start(); oscs.push(o);
    }
  }
  live = !live;
  if (live) ctx.resume();
  setLevel();
  $('audio').textContent = live ? 'audio live' : 'audio muted';
  $('audio').classList.toggle('live', live);
};
function setLevel() { master.gain.setTargetAtTime(live ? $('vol').value / 100 : 0, ctx.currentTime, 0.05); }
$('pitch').oninput = e => { $('pitchV').textContent = e.target.value + ' Hz'; const p = +e.target.value; if (ctx) oscs.forEach(o => o.frequency.setTargetAtTime(p, ctx.currentTime, 0.03)); };
$('vol').oninput = e => { $('volV').textContent = e.target.value + '%'; if (ctx) setLevel(); };

// --- scope -------------------------------------------------------------------
const cv = $('scope'), g2 = cv.getContext('2d'), TOP = 28;
function lane(data, y0, h, color, width) {
  const W = cv.width, n = data.length;
  if (n < 2) return;
  const mid = y0 + h / 2, a = h / 2 - 5, xstep = W / (cap - 1), stride = Math.max(1, Math.floor(n / W));
  g2.strokeStyle = '#1f2b38'; g2.lineWidth = 1; g2.beginPath(); g2.moveTo(0, mid); g2.lineTo(W, mid); g2.stroke();
  g2.strokeStyle = color; g2.lineWidth = width; g2.beginPath();
  for (let k = 0; k < n; k += stride) {
    const x = W - (n - 1 - k) * xstep, y = mid - clamp(data[k], -1, 1) * a;
    if (k === 0) g2.moveTo(x, y); else g2.lineTo(x, y);
  }
  g2.stroke();
}
function draw() {
  const W = cv.width, H = cv.height, h = (H - TOP) / N, now = performance.now();
  g2.clearRect(0, 0, W, H);
  g2.fillStyle = '#5b6b80'; g2.font = '11px ui-monospace,Menlo,monospace';
  g2.fillText('input', 6, 12);
  lane(histIn, 0, TOP - 6, '#5b6b80', 1.2);
  for (let i = 0; i < N; i++) {
    const y0 = TOP + i * h, mid = y0 + h / 2, a = h / 2 - 5;
    if (now - hit[i] < 150) { g2.fillStyle = 'rgba(74,222,128,.08)'; g2.fillRect(0, y0, W, h); }
    const ty = mid - thr * a;
    g2.strokeStyle = 'rgba(251,191,36,.35)'; g2.setLineDash([3, 5]);
    g2.beginPath(); g2.moveTo(0, ty); g2.lineTo(W, ty); g2.stroke(); g2.setLineDash([]);
    lane(hist[i], y0, h, i < 4 ? '#38bdf8' : '#4ade80', 1.4);
    g2.fillStyle = '#5b6b80';
    g2.fillText('n' + i + '   tau ' + tauBase[i].toFixed(3) + ' s, now ' + tauNow[i].toFixed(3) + ' s' + (above[i] ? '   gate' : ''), 6, y0 + 12);
    $('led' + i).className = above[i] ? 'hit' : '';
  }
  requestAnimationFrame(draw);
}
draw();
</script>
</body></html>
)HTML";
