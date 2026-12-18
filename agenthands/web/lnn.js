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
