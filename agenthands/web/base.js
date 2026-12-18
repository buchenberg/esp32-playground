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
