// Agent hands — expose the ESP32 to an MCP client, plus a browser UI.
//
// Board API (all GET, JSON):
//   /status                chip, heap, uptime, RSSI, OTA slot
//   /blink?count&ms&pin    pulse a physical pin
//   /gpio?pin&value        drive one allowlisted physical pin
//   /scan                  nearby WiFi networks
//
// Virtual UI state — what the browser renders and the agent manipulates:
//   /                      the page itself (embedded, no filesystem)
//   /ui/state              {leds, gauge, label, pins, telemetry}
//   /ui/led?id&value       value = 1 | 0 | toggle (default toggle)
//   /ui/gauge?value        0..100
//   /ui/label?text         free text, shown as-is
//
// The virtual elements exist because this board's onboard LED pin is
// unconfirmed: they give the agent something to visibly move with no hardware.

#include <Arduino.h>
#include <ArduinoOTA.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_ota_ops.h>

#include "lnn_core.h"
#include "train_curve.h"

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif
#ifndef OTA_PASSWORD
#define OTA_PASSWORD ""
#endif
#ifndef OTA_HOSTNAME
#define OTA_HOSTNAME "yaah-esp32"
#endif

namespace {

// Safe to drive after boot: no strapping pins, no flash pins, all output-capable.
constexpr uint8_t kSafePins[] = {2, 4, 5, 13, 14, 15, 16, 17, 18, 19,
                                 21, 22, 23, 25, 26, 27, 32, 33};
constexpr size_t kSafePinCount = sizeof(kSafePins) / sizeof(kSafePins[0]);

constexpr uint8_t kDefaultLedPin = 2;
constexpr size_t kVledCount = 8;
constexpr unsigned long kHeartbeatMs = 5000;

WebServer g_server(80);

bool g_vled[kVledCount] = {false};
long g_gauge = 0;
String g_label = "agent hands";
unsigned long g_pulses = 0;
int g_lastPin = -1;
int g_lastValue = -1;
int8_t g_pinState[40];  // last level written per GPIO, -1 = untouched
unsigned long g_lastHeartbeat = 0;
bool g_otaStarted = false;

// --- liquid networks ---------------------------------------------------------
// Two 8-neuron liquid time-constant networks.  Both come from include/
// lnn_core.h, which is the same file training/verify_core.cpp compiles, so what
// runs here is the arithmetic the cross-check proved against torch (mean
// disagreement ~6e-6 over 150 steps).
//
//   hand-picked   weights a human chose; the same dance every boot
//   trained       weights gradient descent chose (training/ltc.py)
//
// Both integrate at 50 Hz on a 20 ms tick, always, whichever one the page is
// looking at.  The page can also stop time and advance one tick at a time, and
// read every intermediate value -- tau, the tau in force, the pull, the step --
// which is the difference between watching dynamics and understanding them.
lnn::Handpicked g_hp;
lnn::Trained g_tr;
float g_trProb[lnn::kClasses];

constexpr unsigned long kLnnDtMs = 20;  // 50 Hz
constexpr float kAutoHz = 0.15f;        // the "breathing" default

enum Drive { kDriveAuto, kDriveManual, kDriveSine };
Drive g_drive = kDriveAuto;
float g_hz = 0.5f;        // sine drive frequency, Hz
float g_manual = 0.0f;    // held signal, -1..1
float g_sinePhase = 0.0f;
float g_signal = 0.0f;    // the input both networks just saw
bool g_paused = false;
bool g_trainedEngine = true;  // which network the page is inspecting
unsigned long g_lnnLast = 0;
unsigned long g_lnnAcc = 0;
unsigned long g_steps = 0;

void initLnn() {
  lnn::handpickedInit(g_hp);
  lnn::trainedInit(g_tr);
  lnn::trainedProbs(g_tr, g_trProb);
}

// Phase is accumulated rather than read off millis(), so pausing freezes the
// input too -- otherwise stepping would show a signal that jumps between ticks.
float driveSignal() {
  if (g_drive == kDriveManual) {
    return g_manual;
  }
  const float hz = (g_drive == kDriveAuto) ? kAutoHz : g_hz;
  g_sinePhase = fmodf(g_sinePhase + 2.0f * PI * hz * lnn::kDt, 2.0f * PI);
  return sinf(g_sinePhase);
}

void lnnStep() {
  g_signal = driveSignal();
  lnn::handpickedStep(g_hp, g_signal);
  lnn::trainedStep(g_tr, g_signal);
  lnn::trainedProbs(g_tr, g_trProb);
  ++g_steps;
}

void lnnTick() {
  const unsigned long now = millis();
  const unsigned long elapsed = now - g_lnnLast;
  g_lnnLast = now;
  if (g_paused) {
    g_lnnAcc = 0;  // stepping is explicit; don't bank time
    return;
  }
  g_lnnAcc += (elapsed > 200) ? 200 : elapsed;  // no burst after a stall
  while (g_lnnAcc >= kLnnDtMs) {
    g_lnnAcc -= kLnnDtMs;
    lnnStep();
  }
}

const char* driveName() {
  switch (g_drive) {
    case kDriveManual:
      return "manual";
    case kDriveSine:
      return "sine";
    default:
      return "auto";
  }
}

bool pinAllowed(long pin) {
  for (size_t i = 0; i < kSafePinCount; ++i) {
    if (kSafePins[i] == pin) {
      return true;
    }
  }
  return false;
}

long argLong(const char* name, long fallback) {
  if (!g_server.hasArg(name)) {
    return fallback;
  }
  const String& raw = g_server.arg(name);
  char* end = nullptr;
  const long value = strtol(raw.c_str(), &end, 10);
  return (end != nullptr && *end == '\0') ? value : fallback;
}

// Minimal JSON string escaping: the label is agent-controlled, so quotes and
// control characters must not be able to break the payload.
String jsonEscape(const String& in) {
  String out;
  out.reserve(in.length() + 8);
  for (size_t i = 0; i < in.length(); ++i) {
    const char c = in[i];
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      out += ' ';
    } else {
      out += c;
    }
  }
  return out;
}

void sendJson(int code, const String& body) { g_server.send(code, "application/json", body); }

void sendError(int code, const String& message) {
  sendJson(code, String("{\"error\":\"") + jsonEscape(message) + "\"}");
}

const char kIndexHtml[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>agent hands</title>
<style>
:root{--bg:#0b0f14;--fg:#c9d4e3;--dim:#5b6b80;--on:#4ade80;--off:#1b2531;--edge:#1f2b38;--accent:#38bdf8}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.5 ui-monospace,SFMono-Regular,Menlo,monospace;padding:26px}
h1{font-size:12px;letter-spacing:.22em;text-transform:uppercase;color:var(--dim);margin:0 0 22px;font-weight:600}
.grid{display:flex;gap:18px;flex-wrap:wrap;align-items:flex-start}
.panel{border:1px solid var(--edge);border-radius:12px;padding:16px 18px;min-width:250px;background:#0d1319}
.panel h2{font-size:10px;letter-spacing:.18em;text-transform:uppercase;color:var(--dim);margin:0 0 14px;font-weight:600}
.leds{display:flex;gap:12px}
.led{width:36px;height:36px;border-radius:50%;background:var(--off);border:1px solid #26333f;cursor:pointer;transition:background .12s,box-shadow .12s,transform .08s}
.led:active{transform:scale(.94)}
.led.on{background:var(--on);border-color:var(--on);box-shadow:0 0 18px rgba(74,222,128,.8)}
.hint{color:var(--dim);font-size:11px;margin:14px 0 0}
.gaugeNum{font-size:30px;color:var(--accent);line-height:1;margin-bottom:10px;font-variant-numeric:tabular-nums}
.bar{height:10px;background:var(--off);border-radius:5px;overflow:hidden}
.bar i{display:block;height:100%;width:0;background:var(--accent);transition:width .2s}
.label{font-size:17px;color:var(--accent);min-height:26px;word-break:break-word}
dl{display:grid;grid-template-columns:auto 1fr;gap:5px 16px;margin:0;font-size:12px}
dt{color:var(--dim)}
dd{margin:0;font-variant-numeric:tabular-nums}
.dot{display:inline-block;width:7px;height:7px;border-radius:50%;background:var(--dim);margin-right:6px;vertical-align:middle}
.dot.live{background:var(--on);box-shadow:0 0 8px rgba(74,222,128,.9)}
.dot{display:inline-block;width:7px;height:7px;border-radius:50%;background:var(--dim);margin-right:6px;vertical-align:middle}
.dot.live{background:var(--on);box-shadow:0 0 8px rgba(74,222,128,.9)}
.neurons{display:flex;gap:6px;align-items:stretch;height:74px;margin-bottom:12px}
.ntrack{position:relative;flex:1;background:var(--off);border-radius:4px;overflow:hidden}
.ntrack::after{content:'';position:absolute;left:0;right:0;top:50%;height:1px;background:#2b3946}
.nbar{position:absolute;left:2px;right:2px;border-radius:2px;background:var(--on);transition:height .07s linear,top .07s linear}
canvas{width:100%;height:auto;display:block;background:#080d12;border:1px solid var(--edge);border-radius:7px}
.ctl{display:flex;align-items:center;gap:10px;margin-top:12px}
.ctl input[type=range]{flex:1;accent-color:#38bdf8}
.chk{color:var(--dim);font-size:11px;display:flex;align-items:center;gap:5px;white-space:nowrap}
.mono{font-variant-numeric:tabular-nums;color:var(--accent);font-size:12px;min-width:38px;text-align:right}
.seg{display:flex;gap:5px}
.seg button{flex:1;background:#111a22;color:var(--dim);border:1px solid var(--edge);border-radius:7px;padding:5px 7px;font:inherit;font-size:11px;cursor:pointer;transition:background .12s,color .12s}
.seg button.on{color:#08111a;background:var(--accent);border-color:var(--accent);font-weight:600}
.btn{background:#111a22;color:var(--fg);border:1px solid var(--edge);border-radius:7px;padding:5px 11px;font:inherit;font-size:11px;cursor:pointer}
.btn.on{color:#08111a;background:var(--on);border-color:var(--on);font-weight:600}
table.n{border-collapse:collapse;font-size:11px;width:100%;font-variant-numeric:tabular-nums}
table.n th{color:var(--dim);font-weight:500;text-align:right;padding:3px 5px;border-bottom:1px solid var(--edge);white-space:nowrap}
table.n th:first-child,table.n td:first-child{text-align:left;color:var(--dim)}
table.n td{text-align:right;padding:3px 5px;transition:background .1s}
table.n tbody tr{cursor:pointer}
table.n tbody tr:hover td{background:#101a23}
table.n tr.sel td{background:#13202b}
table.n tr.sel td:first-child{color:var(--accent)}
.eq{font-size:11px;color:var(--fg);background:#080d12;border:1px solid var(--edge);border-radius:8px;padding:10px 11px;margin-top:12px;white-space:pre;overflow-x:auto;line-height:1.7;color:var(--accent)}
.cbars{display:flex;flex-direction:column;gap:7px}
.crow{display:grid;grid-template-columns:70px 1fr 40px;gap:8px;align-items:center;font-size:10.5px;color:var(--dim)}
.crow.win{color:var(--fg)}
.crow.win .ctrack{box-shadow:0 0 0 1px var(--accent)}
.ctrack{height:13px;background:var(--off);border-radius:4px;overflow:hidden}
.ctrack i{display:block;height:100%;width:0;background:#2b5a72;transition:width .1s linear}
.crow.win .ctrack i{background:var(--accent)}
.verdict{font-size:12px;color:var(--on);margin:12px 0 0;font-variant-numeric:tabular-nums}
</style></head>
<body>
<h1>agent hands &middot; esp32</h1>
<div class="grid">
  <section class="panel">
    <h2>virtual leds</h2>
    <div class="leds" id="leds"></div>
    <p class="hint">click to toggle &middot; the agent drives these over MCP</p>
  </section>
  <section class="panel">
    <h2>gauge</h2>
    <div class="gaugeNum" id="gaugeNum">0</div>
    <div class="bar"><i id="gaugeBar"></i></div>
  </section>
  <section class="panel">
    <h2>label</h2>
    <div class="label" id="label">&mdash;</div>
  </section>
  <section class="panel" style="min-width:440px">
    <h2>liquid network &middot; 8 neurons</h2>
    <div class="seg" id="engine">
      <button data-engine="handpicked">hand-picked</button>
      <button data-engine="trained">trained</button>
    </div>
    <div class="neurons" id="neurons" style="margin-top:12px"></div>
    <canvas id="trace" width="560" height="96"></canvas>
    <p class="hint" id="traceNote">&mdash;</p>
    <div class="ctl">
      <span class="chk">drive</span>
      <span class="seg" style="flex:1">
        <button data-drive="auto">auto 0.15 Hz</button>
        <button data-drive="manual">manual</button>
        <button data-drive="sine">sine</button>
      </span>
    </div>
    <div class="ctl">
      <span class="chk">level</span>
      <input type="range" id="stim" min="0" max="100" value="50" aria-label="manual level">
      <span class="mono" id="uNow">0.00</span>
    </div>
    <div class="ctl">
      <span class="chk">sine Hz</span>
      <input type="range" id="hz" min="30" max="300" value="85" aria-label="sine frequency">
      <span class="mono" id="hzNow">0.85</span>
    </div>
    <div class="ctl">
      <button class="btn" id="pause">pause</button>
      <button class="btn" id="step">step 20 ms</button>
      <span class="mono" id="tick">0</span>
    </div>
    <p class="hint">both networks run every tick &middot; the toggle picks which one you are looking at</p>
  </section>
  <section class="panel" style="min-width:400px">
    <h2>what each neuron is doing</h2>
    <table class="n" id="ntable">
      <thead><tr>
        <th>#</th><th>&tau; base</th><th>&tau; now</th><th id="hDrive">drive</th>
        <th>pull</th><th>state</th><th>&Delta; tick</th>
      </tr></thead>
      <tbody></tbody>
    </table>
    <div class="eq" id="eq">&mdash;</div>
    <p class="hint">click a row to unpack its arithmetic &middot; &tau; <i>now</i> is the time constant in force this tick</p>
  </section>
  <section class="panel" style="min-width:320px">
    <h2>trained classifier</h2>
    <div class="cbars" id="cbars"></div>
    <div class="verdict" id="verdict">&mdash;</div>
    <canvas id="curve" width="330" height="66" style="margin-top:14px"></canvas>
    <p class="hint" id="curveNote">&mdash;</p>
  </section>
  <section class="panel">
    <h2>board</h2>
    <dl>
      <dt>link</dt><dd><span class="dot" id="live"></span><span id="link">connecting</span></dd>
      <dt>ip</dt><dd id="ip">&mdash;</dd>
      <dt>rssi</dt><dd id="rssi">&mdash;</dd>
      <dt>heap</dt><dd id="heap">&mdash;</dd>
      <dt>uptime</dt><dd id="up">&mdash;</dd>
      <dt>slot</dt><dd id="slot">&mdash;</dd>
      <dt>pulses</dt><dd id="pulses">&mdash;</dd>
      <dt>pins</dt><dd id="pins">&mdash;</dd>
    </dl>
  </section>
</div>
<script>
const N = 8;
const leds = document.getElementById('leds');
for (let i = 0; i < N; i++) {
  const d = document.createElement('div');
  d.className = 'led';
  d.title = 'led ' + i;
  d.onclick = () => fetch('/ui/led?id=' + i + '&value=toggle').then(tick);
  leds.appendChild(d);
}
const $ = id => document.getElementById(id);
async function tick() {
  try {
    const s = await (await fetch('/ui/state')).json();
    document.querySelectorAll('.led').forEach((el, i) => el.classList.toggle('on', s.leds[i] === 1));
    $('gaugeNum').textContent = s.gauge;
    $('gaugeBar').style.width = Math.max(0, Math.min(100, s.gauge)) + '%';
    $('label').textContent = s.label || '\u2014';
    $('link').textContent = s.ip ? 'reachable' : 'offline';
    $('live').className = 'dot' + (s.ip ? ' live' : '');
    $('ip').textContent = s.ip || '\u2014';
    $('rssi').textContent = s.rssi_dbm + ' dBm';
    $('heap').textContent = (s.heap_free / 1024).toFixed(1) + ' KiB';
    $('up').textContent = s.uptime_s + ' s';
    $('slot').textContent = s.slot;
    $('pulses').textContent = s.pulses;
    $('pins').textContent = s.pins.length
      ? s.pins.map(p => 'GPIO' + p.pin + '=' + p.value).join(' ')
      : 'untouched';
  } catch (e) {
    $('link').textContent = 'lost';
    $('live').className = 'dot';
  }
}
tick();
setInterval(tick, 500);
</script>
<script>
// Liquid-network panel. Two independent polls: 120 ms for the dynamics (500 ms
// would alias them into a slideshow) and one-off loads for things that never
// change.  Everything drawn here comes from /lnn; nothing is inferred.
(function () {
  const N = 8;
  const BANDS = ['0.30-0.53', '0.53-0.95', '0.95-1.69', '1.69-3.00'];
  const get = id => document.getElementById(id);
  let engine = 'trained';
  let selected = 0;
  let paused = false;
  let mode = 'auto';

  const bars = [];
  const wrap = get('neurons');
  for (let i = 0; i < N; i++) {
    const track = document.createElement('div');
    track.className = 'ntrack';
    const bar = document.createElement('div');
    bar.className = 'nbar';
    track.appendChild(bar);
    wrap.appendChild(track);
    bars.push(bar);
  }

  const cbar = [], crowEl = [], cnum = [];
  for (let k = 0; k < 4; k++) {
    const row = document.createElement('div');
    row.className = 'crow';
    const lab = document.createElement('span');
    lab.textContent = BANDS[k];
    const track = document.createElement('div');
    track.className = 'ctrack';
    const fill = document.createElement('i');
    track.appendChild(fill);
    const num = document.createElement('span');
    num.className = 'mono';
    row.append(lab, track, num);
    get('cbars').appendChild(row);
    cbar.push(fill);
    crowEl.push(row);
    cnum.push(num);
  }

  const tbody = get('ntable').querySelector('tbody');
  const rows = [];
  for (let i = 0; i < N; i++) {
    const tr = document.createElement('tr');
    tr.onclick = () => { selected = i; };
    for (let c = 0; c < 7; c++) tr.appendChild(document.createElement('td'));
    tbody.appendChild(tr);
    rows.push(tr);
  }

  const cv = get('trace'), ctx = cv.getContext('2d');
  const histIn = new Array(200).fill(0);
  const histOut = new Array(200).fill(0);
  const f3 = v => (v >= 0 ? '+' : '') + v.toFixed(3);

  function draw() {
    const w = cv.width, h = cv.height, mid = h / 2;
    ctx.clearRect(0, 0, w, h);
    ctx.strokeStyle = '#1f2b38';
    ctx.beginPath(); ctx.moveTo(0, mid); ctx.lineTo(w, mid); ctx.stroke();
    const line = (data, colour, width, map) => {
      ctx.strokeStyle = colour;
      ctx.lineWidth = width;
      ctx.beginPath();
      data.forEach((v, i) => {
        const x = i * (w / (data.length - 1));
        const y = map(v);
        if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
      });
      ctx.stroke();
    };
    // input, always on a -1..1 axis so its shape is comparable across modes
    line(histIn, '#25333f', 1.5, v => mid - v * (mid - 3));
    if (engine === 'trained') {
      line(histOut, '#38bdf8', 2, v => h - 3 - Math.max(0, Math.min(1, v)) * (h - 6));
    } else {
      line(histOut, '#38bdf8', 2, v => mid - v * (mid - 3));
    }
  }

  function unpack(net) {
    const tau = net.tau[selected], pull = net.act[selected], s = net.s[selected];
    const te = Math.max(1e-4, net.tauEff[selected]);
    const a = Math.min(0.5, 0.02 / te);
    const lines = [];
    if (engine === 'trained') {
      lines.push('neuron ' + selected + '   leak f = ' + net.f[selected].toFixed(3) + '  (learned, from state and input)');
      lines.push('tau now  = ' + tau.toFixed(3) + ' / (1 + ' + net.k.toFixed(2) + ' x ' + net.f[selected].toFixed(3) + ') = ' + te.toFixed(3) + ' s');
    } else {
      lines.push('neuron ' + selected + '   tau now = ' + tau.toFixed(3) + ' / (1 + 2|u|) = ' + te.toFixed(3) + ' s');
    }
    lines.push('step     = min(0.5, 0.02 / ' + te.toFixed(3) + ') = ' + a.toFixed(3) + '   (fraction of the gap closed per tick)');
    lines.push('pull     = ' + f3(pull) + '        state = ' + f3(s) + '        gap = ' + f3(pull - s));
    lines.push('delta s  = ' + a.toFixed(3) + ' x ' + f3(pull - s) + ' = ' + f3(net.delta[selected]));
    lines.push('so s     : ' + f3(s) + '  ->  ' + f3(s + net.delta[selected]));
    return lines.join('\n');
  }

  async function poll() {
    try {
      const st = await (await fetch('/lnn')).json();
      const net = st[engine === 'trained' ? 'tr' : 'hp'];
      mode = st.mode;
      paused = !!st.paused;

      net.s.forEach((v, i) => {
        const bar = bars[i], mag = Math.min(1, Math.abs(v));
        bar.style.height = (mag * 50) + '%';
        bar.style.top = (v >= 0 ? 50 - mag * 50 : 50) + '%';
        bar.style.background = (i === selected) ? '#38bdf8' : (v >= 0 ? '#4ade80' : '#fbbf24');
      });

      rows.forEach((tr, i) => {
        const c = tr.children;
        c[0].textContent = i;
        c[1].textContent = net.tau[i].toFixed(3) + 's';
        c[2].textContent = net.tauEff[i].toFixed(3) + 's';
        c[3].textContent = (engine === 'trained' ? net.f[i].toFixed(3) : f3(net.drive[i]));
        c[4].textContent = f3(net.act[i]);
        c[5].textContent = f3(net.s[i]);
        c[6].textContent = f3(net.delta[i]);
        tr.classList.toggle('sel', i === selected);
      });
      get('hDrive').textContent = engine === 'trained' ? 'leak f' : 'drive';
      get('eq').textContent = unpack(net);

      histIn.push(st.u); histIn.shift();
      histOut.push(engine === 'trained' ? st.tr.prob[st.tr.cls] : st.hp.out);
      histOut.shift();
      draw();

      st.tr.prob.forEach((p, k) => {
        cbar[k].style.width = Math.round(p * 100) + '%';
        cnum[k].textContent = p.toFixed(2);
        crowEl[k].classList.toggle('win', k === st.tr.cls);
      });
      get('verdict').textContent = st.tr.cls + '  ' + BANDS[st.tr.cls] + ' Hz  ' + (st.tr.prob[st.tr.cls] * 100).toFixed(0) + '%';

      get('uNow').textContent = st.u.toFixed(2);
      get('hzNow').textContent = st.hz.toFixed(2);
      get('tick').textContent = st.steps;
      get('pause').textContent = paused ? 'resume' : 'pause';
      get('pause').classList.toggle('on', paused);
      document.querySelectorAll('[data-drive]').forEach(b => b.classList.toggle('on', b.dataset.drive === mode));
      document.querySelectorAll('[data-engine]').forEach(b => b.classList.toggle('on', b.dataset.engine === engine));
      get('traceNote').textContent = engine === 'trained'
        ? 'grey = input (-1..1)  blue = confidence of the winning class (0..1)'
        : 'grey = input, blue = read-out, both on -1..1';
      if (document.activeElement !== get('hz')) {
        get('hz').value = Math.round(st.hz * 100);
      }
    } catch (e) { /* board busy; the next tick recovers */ }
  }

  document.querySelectorAll('[data-engine]').forEach(b => {
    b.onclick = () => {
      engine = b.dataset.engine;
      fetch('/ui/lnn/engine?name=' + engine).then(poll).catch(() => {});
    };
  });
  document.querySelectorAll('[data-drive]').forEach(b => {
    b.onclick = () => fetch('/ui/stimulus?mode=' + b.dataset.drive).then(poll).catch(() => {});
  });
  get('stim').oninput = e => fetch('/ui/stimulus?mode=manual&value=' + e.target.value).catch(() => {});
  get('hz').oninput = e => fetch('/ui/stimulus?mode=sine&hz=' + (e.target.value / 100).toFixed(2)).catch(() => {});
  get('pause').onclick = () => fetch('/ui/lnn/pause?on=' + (paused ? 0 : 1)).then(poll).catch(() => {});
  get('step').onclick = () => fetch('/ui/lnn/step').then(poll).catch(() => {});

  async function loadCurve() {
    const t = await (await fetch('/lnn/training')).json();
    const c = get('curve'), g = c.getContext('2d');
    const w = c.width, h = c.height;
    g.clearRect(0, 0, w, h);
    g.strokeStyle = '#1f2b38';
    [0, 0.5, 1].forEach(v => {
      const y = h - 2 - v * (h - 6);
      g.beginPath(); g.moveTo(0, y); g.lineTo(w, y); g.stroke();
    });
    g.strokeStyle = '#4ade80';
    g.lineWidth = 2;
    g.beginPath();
    t.curve.forEach((pt, i) => {
      const x = 1 + i * (w - 2) / Math.max(1, t.curve.length - 1);
      const y = h - 2 - pt[1] * (h - 6);
      if (i === 0) g.moveTo(x, y); else g.lineTo(x, y);
    });
    g.stroke();
    get('curveNote').textContent = (t.acc * 100).toFixed(1) + '% held out \u00b7 '
      + t.steps + ' gradient steps \u00b7 settles in ' + t.settle_s.toFixed(2) + ' s';
  }

  draw();
  poll();
  setInterval(poll, 120);
  loadCurve().catch(() => {});
})();
</script>
</body></html>
)HTML";

void handleIndex() { g_server.send_P(200, "text/html", kIndexHtml); }

void handleStatus() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  String body = "{";
  body += "\"chip\":\"" + String(ESP.getChipModel()) + "\"";
  body += ",\"revision\":" + String(ESP.getChipRevision());
  body += ",\"cores\":" + String(ESP.getChipCores());
  body += ",\"cpu_mhz\":" + String(getCpuFrequencyMhz());
  body += ",\"flash_bytes\":" + String(ESP.getFlashChipSize());
  body += ",\"heap_free\":" + String(ESP.getFreeHeap());
  body += ",\"uptime_s\":" + String(millis() / 1000);
  body += ",\"slot\":\"" + String(running != nullptr ? running->label : "unknown") + "\"";
  body += ",\"hostname\":\"" + String(OTA_HOSTNAME) + ".local\"";
  body += ",\"mac\":\"" + WiFi.macAddress() + "\"";
  body += ",\"ip\":\"" +
          (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("")) + "\"";
  body += ",\"rssi_dbm\":" + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);
  body += ",\"default_led_pin\":" + String(kDefaultLedPin);
  body += ",\"pulses\":" + String(g_pulses);
  body += ",\"last_pin\":" + String(g_lastPin);
  body += ",\"last_value\":" + String(g_lastValue);

  String allowed;
  for (size_t i = 0; i < kSafePinCount; ++i) {
    if (i > 0) {
      allowed += ",";
    }
    allowed += String(kSafePins[i]);
  }
  body += ",\"safe_pins\":[" + allowed + "]";
  body += "}";
  sendJson(200, body);
}

void handleUiState() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  String body = "{\"leds\":[";
  for (size_t i = 0; i < kVledCount; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += g_vled[i] ? "1" : "0";
  }
  body += "],\"gauge\":" + String(g_gauge);
  body += ",\"label\":\"" + jsonEscape(g_label) + "\"";
  body += ",\"lnn_out\":" + String(g_hp.out, 3);
  body += ",\"stim\":" + String(g_signal, 3);
  body += ",\"lnn_auto\":" + String(g_drive == kDriveAuto ? 1 : 0);
  body += ",\"pulses\":" + String(g_pulses);
  body += ",\"heap_free\":" + String(ESP.getFreeHeap());
  body += ",\"uptime_s\":" + String(millis() / 1000);
  body += ",\"slot\":\"" + String(running != nullptr ? running->label : "unknown") + "\"";
  body += ",\"ip\":\"" +
          (WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : String("")) + "\"";
  body += ",\"rssi_dbm\":" + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0);

  body += ",\"pins\":[";
  bool first = true;
  for (int pin = 0; pin < 40; ++pin) {
    if (g_pinState[pin] < 0) {
      continue;
    }
    if (!first) {
      body += ",";
    }
    first = false;
    body += String("{\"pin\":") + pin + ",\"value\":" + g_pinState[pin] + "}";
  }
  body += "]}";
  sendJson(200, body);
}

void handleUiLed() {
  const long id = argLong("id", -1);
  if (id < 0 || (size_t)id >= kVledCount) {
    sendError(400, String("id must be 0..") + (kVledCount - 1));
    return;
  }

  const String want = g_server.hasArg("value") ? g_server.arg("value") : String("toggle");
  bool next;
  if (want == "toggle") {
    next = !g_vled[id];
  } else if (want == "1" || want == "on") {
    next = true;
  } else if (want == "0" || want == "off") {
    next = false;
  } else {
    sendError(400, "value must be 1, 0, or toggle");
    return;
  }
  g_vled[id] = next;

  Serial.printf("ui: led %ld -> %d\n", id, next ? 1 : 0);
  sendJson(200, String("{\"ok\":true,\"id\":") + id + ",\"value\":" + (next ? 1 : 0) + "}");
}

void handleUiGauge() {
  if (!g_server.hasArg("value")) {
    sendError(400, "value required (0..100)");
    return;
  }
  g_gauge = max(0L, min(100L, argLong("value", 0)));
  Serial.printf("ui: gauge -> %ld\n", g_gauge);
  sendJson(200, String("{\"ok\":true,\"gauge\":") + g_gauge + "}");
}

void handleUiLabel() {
  g_label = g_server.arg("text");
  if (g_label.length() > 120) {
    g_label = g_label.substring(0, 120);
  }
  Serial.printf("ui: label -> \"%s\"\n", g_label.c_str());
  sendJson(200, String("{\"ok\":true,\"label\":\"") + jsonEscape(g_label) + "\"}");
}

void appendFloats(String& body, const float* v, size_t n, int digits) {
  body += "[";
  for (size_t i = 0; i < n; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += String(v[i], digits);
  }
  body += "]";
}

// Everything the page needs to draw either network, internals included: per
// neuron its base time constant, the tau in force this step, what is pulling
// it, and how far it moved.  Numbers rather than adjectives, because the whole
// point is that you can check the arithmetic yourself.
void handleLnn() {
  String body = "{";
  body += "\"dt_ms\":" + String(kLnnDtMs);
  body += ",\"mode\":\"" + String(driveName()) + "\"";
  body += ",\"paused\":" + String(g_paused ? 1 : 0);
  body += ",\"steps\":" + String(g_steps);
  body += ",\"u\":" + String(g_signal, 4);
  body += ",\"engine\":\"" + String(g_trainedEngine ? "trained" : "handpicked") + "\"";

  body += ",\"hp\":{\"s\":";
  appendFloats(body, g_hp.s, lnn::kNeurons, 4);
  body += ",\"tau\":";
  appendFloats(body, g_hp.tau, lnn::kNeurons, 4);
  body += ",\"tauEff\":";
  appendFloats(body, g_hp.tauEff, lnn::kNeurons, 4);
  body += ",\"drive\":";
  appendFloats(body, g_hp.drive, lnn::kNeurons, 3);
  body += ",\"act\":";
  appendFloats(body, g_hp.act, lnn::kNeurons, 4);
  body += ",\"delta\":";
  appendFloats(body, g_hp.delta, lnn::kNeurons, 5);
  body += ",\"out\":" + String(g_hp.out, 4) + "}";

  body += ",\"tr\":{\"s\":";
  appendFloats(body, g_tr.s, lnn::kNeurons, 4);
  body += ",\"tau\":";
  appendFloats(body, lnn::kTauBase, lnn::kNeurons, 4);
  body += ",\"tauEff\":";
  appendFloats(body, g_tr.tauEff, lnn::kNeurons, 4);
  body += ",\"f\":";
  appendFloats(body, g_tr.f, lnn::kNeurons, 4);
  body += ",\"act\":";
  appendFloats(body, g_tr.act, lnn::kNeurons, 4);
  body += ",\"delta\":";
  appendFloats(body, g_tr.delta, lnn::kNeurons, 5);
  body += ",\"prob\":";
  appendFloats(body, g_trProb, lnn::kClasses, 4);
  body += ",\"cls\":" + String(lnn::trainedClass(g_tr));
  body += ",\"k\":" + String(lnn::kLeakGain, 3) + "}";

  // Flat aliases of the selected network, so older clients keep working: this
  // is the shape the panel used before the trained network existed.
  const bool trained = g_trainedEngine;
  body += ",\"s\":";
  appendFloats(body, trained ? g_tr.s : g_hp.s, lnn::kNeurons, 4);
  body += ",\"tau\":";
  appendFloats(body, trained ? lnn::kTauBase : g_hp.tau, lnn::kNeurons, 4);
  body += ",\"out\":" + String(trained ? g_trProb[lnn::trainedClass(g_tr)] : g_hp.out, 4);
  body += ",\"stim\":" + String(g_signal, 4);
  body += ",\"auto\":" + String(g_drive == kDriveAuto ? 1 : 0);
  body += ",\"hz\":" + String(g_drive == kDriveAuto ? kAutoHz : g_hz, 3);
  body += "}";
  sendJson(200, body);
}

// What training measured, so the page plots the run rather than a number
// somebody typed in.
void handleLnnTraining() {
  String body = "{\"acc\":" + String(lnn::kFinalAcc, 4);
  body += ",\"steps\":" + String(lnn::kTrainSteps);
  body += ",\"settle_s\":" + String(lnn::kSettleS, 3);
  body += ",\"bands\":[0.300,0.533,0.949,1.687,3.000]";
  body += ",\"curve\":[";
  for (int i = 0; i < lnn::kCurveCount; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += "[" + String(lnn::kCurveSteps[i]) + "," + String(lnn::kCurveAcc[i], 4) + "]";
  }
  body += "]}";
  sendJson(200, body);
}

// Drive the network: mode=auto|manual|sine, value=0..100, hz=0.05..10.
void handleStimulus() {
  if (g_server.hasArg("mode")) {
    const String mode = g_server.arg("mode");
    if (mode == "auto") {
      g_drive = kDriveAuto;
    } else if (mode == "manual") {
      g_drive = kDriveManual;
    } else if (mode == "sine") {
      g_drive = kDriveSine;
    } else {
      sendError(400, "mode must be auto, manual or sine");
      return;
    }
  }
  if (g_server.hasArg("hz")) {
    const float hz = g_server.arg("hz").toFloat();
    if (!(hz > 0.0f)) {
      sendError(400, "hz must be a positive number");
      return;
    }
    g_hz = (hz < 0.05f) ? 0.05f : ((hz > 10.0f) ? 10.0f : hz);
    g_drive = kDriveSine;
  }
  if (g_server.hasArg("value")) {
    const long raw = argLong("value", 0);
    g_manual = static_cast<float>(max(0L, min(100L, raw))) / 50.0f - 1.0f;  // 0..100 -> -1..1
    g_drive = kDriveManual;
  }
  String body = "{\"ok\":true,\"mode\":\"";
  body += driveName();
  body += "\",\"hz\":" + String(g_hz, 3);
  body += ",\"u\":" + String(g_signal, 3);
  body += ",\"stim\":" + String(g_manual, 3);
  body += ",\"auto\":" + String(g_drive == kDriveAuto ? 1 : 0) + "}";
  sendJson(200, body);
}

// Freeze the integration, or advance it by exactly one 20 ms tick.  Stepping is
// how the machinery stops being magic: every bar moves by one fixed formula,
// once per tick, and nothing else happens in between.
void handleLnnPause() {
  const String on = g_server.arg("on");
  if (on == "0") {
    g_paused = false;
  } else if (on == "1") {
    g_paused = true;
  } else {
    g_paused = !g_paused;
  }
  sendJson(200, String("{\"ok\":true,\"paused\":") + String(g_paused ? 1 : 0) + "}");
}

void handleLnnStep() {
  g_paused = true;  // stepping implies stopped
  lnnStep();
  sendJson(200, String("{\"ok\":true,\"paused\":1,\"steps\":") + String(g_steps) + "}");
}

void handleLnnEngine() {
  const String name = g_server.arg("name");
  if (name == "trained") {
    g_trainedEngine = true;
  } else if (name == "handpicked") {
    g_trainedEngine = false;
  } else {
    sendError(400, "name must be trained or handpicked");
    return;
  }
  sendJson(200, String("{\"ok\":true,\"engine\":\"") + name + "\"}");
}

void handleBlink() {
  const long pin = argLong("pin", kDefaultLedPin);
  const long count = max(1L, min(20L, argLong("count", 3)));
  const long ms = max(20L, min(1000L, argLong("ms", 120)));

  if (!pinAllowed(pin)) {
    sendError(400, String("pin ") + pin + " not allowlisted");
    return;
  }

  // Deliberately blocking: the reply itself doubles as completion.
  pinMode((uint8_t)pin, OUTPUT);
  for (long i = 0; i < count; ++i) {
    digitalWrite((uint8_t)pin, HIGH);
    delay((unsigned long)ms);
    digitalWrite((uint8_t)pin, LOW);
    delay((unsigned long)ms);
    ++g_pulses;
  }
  g_lastPin = (int)pin;
  g_lastValue = 0;
  g_pinState[pin] = 0;

  sendJson(200, String("{\"ok\":true,\"pin\":") + pin + ",\"count\":" + count +
                    ",\"ms\":" + ms + ",\"pulses\":" + String(g_pulses) + "}");
}

void handleGpio() {
  const long pin = argLong("pin", -1);
  const long value = argLong("value", -1);

  if (!pinAllowed(pin)) {
    sendError(400, String("pin ") + pin + " not allowlisted");
    return;
  }
  if (value != 0 && value != 1) {
    sendError(400, "value must be 0 or 1");
    return;
  }

  pinMode((uint8_t)pin, OUTPUT);
  digitalWrite((uint8_t)pin, value == 1 ? HIGH : LOW);
  g_lastPin = (int)pin;
  g_lastValue = (int)value;
  g_pinState[pin] = (int8_t)value;

  sendJson(200, String("{\"ok\":true,\"pin\":") + pin + ",\"value\":" + value + "}");
}

void handleScan() {
  const int found = WiFi.scanNetworks(/*async=*/false, /*show_hidden=*/false);
  String body = String("{\"count\":") + found + ",\"networks\":[";
  for (int i = 0; i < found; ++i) {
    if (i > 0) {
      body += ",";
    }
    body += "{\"ssid\":\"" + jsonEscape(WiFi.SSID(i)) + "\",\"rssi_dbm\":" + String(WiFi.RSSI(i)) +
            ",\"channel\":" + String(WiFi.channel(i)) + "}";
  }
  body += "]}";
  WiFi.scanDelete();

  // A scan briefly drops the link; the core reconnects on its own.
  sendJson(200, body);
}

void handleNotFound() { sendError(404, "no such endpoint"); }

void startOta() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  if (OTA_PASSWORD[0] != '\0' && strstr(OTA_PASSWORD, "CHANGEME") == nullptr) {
    ArduinoOTA.setPassword(OTA_PASSWORD);
  }
  ArduinoOTA.onStart([]() { Serial.println("ota: start"); });
  ArduinoOTA.onEnd([]() { Serial.println("ota: done, rebooting"); });
  ArduinoOTA.onError([](ota_error_t error) { Serial.printf("ota: error[%u]\n", error); });
  ArduinoOTA.begin();
  g_otaStarted = true;
  Serial.printf("ota:       ready at %s.local:3232\n", OTA_HOSTNAME);
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);

  for (int i = 0; i < 40; ++i) {
    g_pinState[i] = -1;
  }
  initLnn();

  Serial.println();
  Serial.println("=== agent hands ===");
  Serial.printf("chip:      %s rev %d\n", ESP.getChipModel(), ESP.getChipRevision());
  const esp_partition_t* running = esp_ota_get_running_partition();
  Serial.printf("slot:      %s\n", running != nullptr ? running->label : "unknown");
  Serial.println("api:       / /ui/state /status /blink /gpio /scan");
  Serial.printf("lnn:       trained %s, %d curve points\n",
                lnn::kFinalAcc > 0.9f ? "ready" : "untrained", lnn::kCurveCount);

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("wifi:      joining \"%s\"...\n", WIFI_SSID);

  g_server.on("/", HTTP_GET, handleIndex);
  g_server.on("/ui/state", HTTP_GET, handleUiState);
  g_server.on("/ui/led", HTTP_GET, handleUiLed);
  g_server.on("/ui/gauge", HTTP_GET, handleUiGauge);
  g_server.on("/ui/label", HTTP_GET, handleUiLabel);
  g_server.on("/ui/stimulus", HTTP_GET, handleStimulus);
  g_server.on("/lnn", HTTP_GET, handleLnn);
  g_server.on("/lnn/training", HTTP_GET, handleLnnTraining);
  g_server.on("/ui/lnn/pause", HTTP_GET, handleLnnPause);
  g_server.on("/ui/lnn/step", HTTP_GET, handleLnnStep);
  g_server.on("/ui/lnn/engine", HTTP_GET, handleLnnEngine);
  g_server.on("/status", HTTP_GET, handleStatus);
  g_server.on("/blink", HTTP_GET, handleBlink);
  g_server.on("/gpio", HTTP_GET, handleGpio);
  g_server.on("/scan", HTTP_GET, handleScan);
  g_server.onNotFound(handleNotFound);
  g_server.begin();
  Serial.println("http:      listening on :80");
  Serial.println("===================");
}

void loop() {
  const unsigned long now = millis();

  lnnTick();  // 50 Hz integration, independent of HTTP traffic
  if (WiFi.status() == WL_CONNECTED) {
    if (!g_otaStarted) {
      Serial.printf("wifi:      connected, ip=%s rssi=%d\n", WiFi.localIP().toString().c_str(),
                    WiFi.RSSI());
      startOta();
    }
    g_server.handleClient();
  }

  if (g_otaStarted) {
    ArduinoOTA.handle();
  }

  if (now - g_lastHeartbeat >= kHeartbeatMs) {
    g_lastHeartbeat = now;
    Serial.printf("[%lus] heap=%lu pulses=%lu ui_leds=", now / 1000, ESP.getFreeHeap(), g_pulses);
    for (size_t i = 0; i < kVledCount; ++i) {
      Serial.print(g_vled[i] ? '1' : '0');
    }
    Serial.println();
  }
}
