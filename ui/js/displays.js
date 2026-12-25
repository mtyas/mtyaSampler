// Live displays: waveform + markers, grain cloud, filter response, envelope and LFO shapes.
// Each one redraws when the parameters it depends on change.

import { fmt, appScale } from './controls.js';
import { toNorm, fromNorm } from './bridge.js';

const $ = (id) => document.getElementById(id);
const rnd = (i, k) => Math.abs(Math.sin(i * k) * 43758.5453) % 1;

// Placeholder waveform until the C++ side sends real peak data (see CLAUDE.md, "Waveform peaks").
export function wavePath(points = 360, w = 1000, mid = 100, up = 92, down = 88, seed = 12.9898) {
  let top = ''; const bot = [];
  for (let i = 0; i <= points; i++) {
    const x = i / points;
    const env = (1 - Math.exp(-x * 60)) * Math.exp(-x * 1.6) * 0.88 + 0.05;
    const amp = 0.55 + 0.45 * Math.abs(Math.sin(i * 0.37) + 0.5 * Math.sin(i * 0.11));
    const a = Math.min(0.95, env * (0.35 + 0.65 * rnd(i, seed)) * amp);
    const X = (x * w).toFixed(1);
    top += (i ? ' L' : 'M') + X + ' ' + (mid - a * up).toFixed(1);
    bot.push(X + ' ' + (mid + a * down).toFixed(1));
  }
  return top + ' L' + bot.reverse().join(' L') + ' Z';
}

export function peaksPath(peaks, w = 1000, mid = 100, h = 92) {
  // peaks: array of [min, max] in -1..1
  const n = peaks.length; if (!n) return '';
  let top = ''; const bot = [];
  peaks.forEach(([mn, mx], i) => {
    const X = (i / (n - 1) * w).toFixed(1);
    top += (i ? ' L' : 'M') + X + ' ' + (mid - mx * h).toFixed(1);
    bot.push(X + ' ' + (mid - mn * h).toFixed(1));
  });
  return top + ' L' + bot.reverse().join(' L') + ' Z';
}

export function setupDisplays(bridge) {
  const P = (id) => bridge.param(id);
  const val = (id) => P(id).getValue();
  const on = (ids, fn) => { ids.forEach((id) => P(id).onChange(fn)); fn(); };

  // ---------- waveform ----------
  // The markers show the selected sample's own points (fractions 0–1), set with setRegion().
  let region = { start: 0, end: 1, loopStart: 0.3, loopEnd: 0.8 };
  $('w-path').setAttribute('d', wavePath());
  const setDuration = (sec) => {
    $('ruler').innerHTML = [0, 1, 2, 3, 4, 5, 6].map((i) => {
      const t = sec * i / 6;
      return `<span>${sec >= 10 ? t.toFixed(0) : t.toFixed(t < 1 && sec < 2 ? 2 : 1)}s</span>`;
    }).join('');
  };
  setDuration(4.8);
  let slices = '';
  const drawWave = () => {
    const s = region.start * 1000, e = Math.max(s, region.end * 1000);
    const ls = region.loopStart * 1000, le = Math.max(ls, region.loopEnd * 1000);
    const mode = val('play_mode');          // 0 one-shot 1 loop 2 ping-pong 3 slice 4 granular
    const loop = mode === 1 || mode === 2;
    $('w-pre').setAttribute('width', s);
    $('w-post').setAttribute('x', e); $('w-post').setAttribute('width', 1000 - e);
    $('w-se').setAttribute('d', `M${s} 0 V200 M${e} 0 V200`);
    $('w-loop').setAttribute('x', ls); $('w-loop').setAttribute('width', le - ls);
    $('w-loop').style.display = loop ? '' : 'none';
    $('w-looplines').setAttribute('d', loop ? `M${ls} 0 V200 M${le} 0 V200` : '');
    slices = '';
    if (mode === 3) {
      // The sample's own slices, or 16 equal ones
      const own = region.slices && region.slices.length ? region.slices.map((p) => p * 1000).filter((x) => x > s + 1 && x < e - 1) : Array.from({ length: 15 }, (_, i) => s + (i + 1) * (e - s) / 16);
      for (const x of own) slices += `M${x.toFixed(1)} 0 V200 `;
    }
    $('w-slices').setAttribute('d', slices);
    const gp = s + val('grn_pos') / 100 * (e - s), gw = 20 + val('grn_spray') * 2.4 * (e - s) / 1000;   // inside the start–end range, like the engine
    $('w-grain').style.display = mode === 4 ? '' : 'none';
    $('w-grain-win').setAttribute('x', gp - gw / 2); $('w-grain-win').setAttribute('width', gw);
    let g = '';
    const n = Math.round(4 + val('grn_density') / 4);
    for (let i = 0; i < n; i++) {
      const x = (gp - gw / 2 + rnd(i + 3, 78.233) * gw).toFixed(1);
      const y = 30 + rnd(i + 7, 39.425) * 120, len = 6 + val('grn_size') / 6;
      g += `M${x} ${y.toFixed(1)} L${x} ${(y + len).toFixed(1)} `;
    }
    $('w-grains').setAttribute('d', g);
    // Markers sit centred on their line, but stay inside the waveform at the very edges
    const place = (id, x, show = true) => {
      const m = $(id); m.style.left = (x / 10) + '%'; m.hidden = !show;
      m.style.transform = x < 15 ? 'translateX(0)' : x > 985 ? 'translateX(-100%)' : '';
    };
    place('m-s', s); place('m-e', e); place('m-l1', ls, loop); place('m-l2', le, loop);
    const mg = $('m-g'); mg.hidden = mode !== 4; mg.style.left = Math.min(80, (gp + gw / 2) / 10 + 0.5) + '%';
    mg.textContent = 'Grain · pos ' + val('grn_pos').toFixed(1) + '%';
  };
  on(['play_mode', 'grn_pos', 'grn_spray', 'grn_density', 'grn_size'], drawWave);

  // ---------- dragging in the small pictures ----------
  // `start(e)` looks at where the drag begins and returns a list of { p, move(dx, dy, x) }: one for each
  // parameter it moves, dx and dy in unscaled pixels from the start (Shift = fine), x the pointer's
  // place in the picture (0-1). `hover(x, y)` gives the cursor. Double-click resets `reset()`.
  const clamp01 = (x) => Math.max(0, Math.min(1, x));
  function draggable(svg, { hover, start, reset }) {
    const at = (e) => { const r = svg.getBoundingClientRect(); return [(e.clientX - r.left) / r.width * 260, (e.clientY - r.top) / r.height * 64]; };
    svg.style.touchAction = 'none';
    svg.addEventListener('pointermove', (e) => { if (!svg.hasPointerCapture(e.pointerId)) svg.style.cursor = hover(...at(e)); });
    svg.addEventListener('pointerdown', (e) => {
      if (e.button !== 0) return;
      e.preventDefault();
      const parts = start(...at(e));
      const drags = parts.map((d) => ({ ...d, from: d.p.getNorm() }));
      try { svg.setPointerCapture(e.pointerId); } catch { /* pointer already gone */ }
      drags.forEach((d) => d.p.begin());
      svg.closest('.disp').classList.add('held');
      let x = e.clientX, y = e.clientY, dx = 0, dy = 0;
      const move = (ev) => {
        const k = (ev.shiftKey ? 0.2 : 1) / appScale();
        dx += (ev.clientX - x) * k; dy += (y - ev.clientY) * k; x = ev.clientX; y = ev.clientY;
        drags.forEach((d) => d.p.setNorm(clamp01(d.move(d.from, dx, dy))));
      };
      const up = () => {
        drags.forEach((d) => d.p.end());
        svg.closest('.disp').classList.remove('held');
        for (const [n, f] of [['pointermove', move], ['pointerup', up], ['pointercancel', up]]) svg.removeEventListener(n, f);
      };
      for (const [n, f] of [['pointermove', move], ['pointerup', up], ['pointercancel', up]]) svg.addEventListener(n, f);
    });
    svg.addEventListener('dblclick', () => reset().forEach((p) => { p.begin(); p.setValue(p.spec.default); p.end(); }));
  }
  const WIDE = 264;                                  // the pictures' width in unscaled pixels
  const along = (px) => (from, dx) => from + dx / px;
  const up = (px) => (from, dx, dy) => from + dy / px;
  const dot = (x, y) => `M${x.toFixed(1)} ${y.toFixed(1)} l0.01 0`;
  const say = (id, text) => { $(id).textContent = text; };
  const show = (id) => fmt(P(id).spec, val(id));

  // ---------- grain cloud: drag for position (across) and spray (up) ----------
  $('g-wave').setAttribute('d', wavePath(130, 260, 32, 30, 30, 7.13));
  draggable($('g-wave').closest('svg'), {
    hover: () => 'move',
    start: (x) => {
      const p = P('grn_pos');
      if (Math.abs(x - val('grn_pos') * 2.6) > 6 + val('grn_spray') * 0.7) p.setNorm(clamp01(x / 260));   // outside the cloud: bring it here
      return [{ p, move: along(WIDE) }, { p: P('grn_spray'), move: up(110) }];
    },
    reset: () => [P('grn_pos'), P('grn_spray')]
  });
  on(['grn_pos', 'grn_spray', 'grn_density', 'grn_size', 'grn_freeze'], () => {
    const cx = val('grn_pos') / 100 * 260, w = 12 + val('grn_spray') * 1.4;
    const n = Math.round(6 + val('grn_density') * 0.8);
    let d = '';
    for (let i = 0; i < n; i++) d += dot(cx - w / 2 + rnd(i + 1, 11.7) * w, 8 + rnd(i + 5, 3.91) * 48) + ' ';
    $('g-cloud').setAttribute('d', d);
    $('g-cloud').setAttribute('stroke-width', (2 + val('grn_size') / 60).toFixed(1));
    $('g-cloud').setAttribute('opacity', val('grn_freeze') ? '1' : '.9');
    $('g-pos').setAttribute('x1', cx); $('g-pos').setAttribute('x2', cx);
  });

  // ---------- filter response (approximate magnitude, for display only) ----------
  // Drag the curve: cutoff across, resonance up. The bar at the bottom is how far Env 2 opens or
  // closes the filter (Env Amt); drag its end.
  const hzToX = (f) => Math.log(Math.max(f, 1) / 20) / Math.log(1000) * 260;
  const ENV_OCTAVES = 6, OCTAVE = 260 / Math.log2(1000);          // Env Amt at 100 %, like the engine; picture units per octave
  const envEnd = () => hzToX(val('flt_cutoff')) + val('flt_envamt') / 100 * ENV_OCTAVES * OCTAVE;
  const nearBar = (x, y) => y > 52 && Math.abs(x - Math.max(3, Math.min(257, envEnd()))) < 9;
  draggable($('f-curve').closest('svg'), {
    hover: (x, y) => nearBar(x, y) ? 'ew-resize' : 'move',
    start: (x, y) => nearBar(x, y)
      ? [{ p: P('flt_envamt'), move: (from, dx) => from + dx / WIDE * 260 / OCTAVE / ENV_OCTAVES / 2 }]
      : [{ p: P('flt_cutoff'), move: (from, dx) => toNorm(P('flt_cutoff').spec, fromNorm(P('flt_cutoff').spec, from) * Math.pow(1000, dx / WIDE)) },
         { p: P('flt_reso'), move: up(110) }],
    reset: () => [P('flt_cutoff'), P('flt_reso'), P('flt_envamt')]
  });
  const response = (f, fc, type, res) => {
    // Same as the engine up to 90 %; above that the filter self-oscillates (drawn as a very sharp peak)
    const Q = res <= 0.9 ? 0.707 + res * 9 : Math.min(40, 8.807 + (res - 0.9) * 300), w = f / fc;
    const den = (q) => Math.sqrt((1 - w * w) ** 2 + (w / q) ** 2);
    let h;
    if (type === 0) h = (1 / den(Q)) * (1 / den(0.707));           // LP24
    else if (type === 1) h = 1 / den(Q);                           // LP12
    else if (type === 2) h = (w / Q) / den(Q) * Math.max(1, Q / 2); // BP
    else if (type === 3) h = (w * w) / den(Q);                     // HP
    else { const g = 0.2 + res * 0.75; h = Math.sqrt(1 + g * g + 2 * g * Math.cos(2 * Math.PI * w)) / (1 + g); } // comb
    return Math.max(3, Math.min(63, 24 - 20 * Math.log10(Math.max(h, 1e-4)) * 0.9));
  };
  const filterPath = (fc, res) => {
    let d = '';
    for (let i = 0; i <= 130; i++) d += (i ? ' L' : 'M') + i * 2 + ' ' + response(20 * Math.pow(1000, i / 130), fc, val('flt_type'), res).toFixed(1);
    return d;
  };
  on(['flt_type', 'flt_cutoff', 'flt_reso', 'flt_envamt'], () => {
    const fc = val('flt_cutoff'), res = val('flt_reso') / 100, d = filterPath(fc, res), x = hzToX(fc);
    $('f-curve').setAttribute('d', d);
    $('f-fill').setAttribute('d', d + ' L260 64 L0 64 Z');
    $('f-dot').setAttribute('d', dot(Math.max(3, Math.min(257, x)), response(fc, fc, val('flt_type'), res)));
    const end = Math.max(3, Math.min(257, envEnd()));
    $('f-env').setAttribute('d', `M${Math.max(3, Math.min(257, x)).toFixed(1)} 58 L${end.toFixed(1)} 58`);
    $('f-envdot').setAttribute('d', dot(end, 58));
    say('f-read', `${show('flt_cutoff')} · ${show('flt_reso')}`);
  });

  // ---------- envelope (current tab): straight lines, as the engine plays them ----------
  // Drag the first dot for the attack, the second for decay (across) and sustain (up), the last for the
  // release, the flat part for the sustain alone. Widths follow the knobs, not the clock.
  let envN = 1;
  const TOP = 5, FLOOR = 61, HOLD = 40;
  const envId = (k) => `env${envN}_${k}`;
  const envShape = () => {
    const n = (k) => P(envId(k)).getNorm(), s = val(envId('sustain')) / 100;
    const x1 = 3 + 60 * n('attack'), x2 = x1 + 5 + 60 * n('decay'), x3 = x2 + HOLD, x4 = x3 + 5 + 80 * n('release');
    return { x1, x2, x3, x4, s, sy: FLOOR - (FLOOR - TOP) * s };
  };
  const envPart = (x, y) => {
    const e = envShape();
    const near = [['attack', e.x1, TOP], ['decay', e.x2, e.sy], ['release', e.x4, FLOOR]].map(([k, px, py]) => [k, Math.hypot(px - x, (py - y) * 1.1)]).sort((a, b) => a[1] - b[1])[0];
    if (near[1] < 14) return near[0];
    return x < e.x1 ? 'attack' : x < e.x2 ? 'decay' : x < e.x3 ? 'sustain' : 'release';
  };
  draggable($('e-curve').closest('svg'), {
    hover: (x, y) => ({ attack: 'ew-resize', decay: 'move', sustain: 'ns-resize', release: 'ew-resize' })[envPart(x, y)],
    start: (x, y) => {
      const part = envPart(x, y), level = { p: P(envId('sustain')), move: up(64) };
      if (part === 'sustain') return [level];
      const time = { p: P(envId(part)), move: along(part === 'release' ? 80 : 60) };
      return part === 'decay' ? [time, level] : [time];
    },
    reset: () => ['attack', 'decay', 'sustain', 'release'].map((k) => P(envId(k)))
  });
  const drawEnv = () => {
    const { x1, x2, x3, x4, sy } = envShape();
    const d = `M3 ${FLOOR} L${x1.toFixed(1)} ${TOP} L${x2.toFixed(1)} ${sy.toFixed(1)} L${x3.toFixed(1)} ${sy.toFixed(1)} L${x4.toFixed(1)} ${FLOOR}`;
    const color = envN === 3 ? 'var(--mod)' : 'var(--acc)';
    $('e-curve').setAttribute('d', d); $('e-curve').setAttribute('stroke', color);
    $('e-fill').setAttribute('d', d + ' Z'); $('e-fill').setAttribute('fill', color);
    $('e-dots').setAttribute('d', dot(x1, TOP) + ' ' + dot(x2, sy) + ' ' + dot(x4, FLOOR)); $('e-dots').setAttribute('stroke', color);
    say('e-read', `${show(envId('attack'))} · ${show(envId('decay'))} · ${show(envId('sustain'))} · ${show(envId('release'))}`);
  };
  for (let i = 1; i <= 3; i++) ['attack', 'decay', 'sustain', 'release'].forEach((k) => P(`env${i}_${k}`).onChange(() => i === envN && drawEnv()));

  // ---------- LFO (current tab), as it runs from the start of a note ----------
  // Drag across for the rate, up for the depth.
  const SH = [0.6, -0.3, 0.9, -0.8, 0.2, -0.5, 0.75, -0.1];
  const shapes = [
    (t) => Math.sin(t * 2 * Math.PI),
    (t) => { const u = t % 1; return u < 0.25 ? u * 4 : u < 0.75 ? 2 - u * 4 : u * 4 - 4; },
    (t) => 1 - 2 * (t % 1),
    (t) => (t % 1) < 0.5 ? 1 : -1,
    (t) => SH[Math.floor(t) % 8]                       // a new value every cycle
  ];
  let lfoN = 1;
  const lfo = (k) => val(`lfo${lfoN}_${k}`);
  // Time shown: a few cycles, more when a slow fade-in needs the room
  const lfoSpan = () => {
    const rate = lfo('rate'), few = (1 + Math.round(P(`lfo${lfoN}_rate`).getNorm() * 5)) / rate;
    return Math.min(Math.max(few, lfo('fade') / 1000 * 1.3), Math.max(few, 14 / rate));
  };
  draggable($('l-curve').closest('svg'), {
    hover: () => 'move',
    start: () => [{ p: P(`lfo${lfoN}_rate`), move: along(WIDE) }, { p: P(`lfo${lfoN}_depth`), move: up(74) }],
    reset: () => [P(`lfo${lfoN}_rate`), P(`lfo${lfoN}_depth`)]
  });
  const drawLfo = () => {
    const f = shapes[lfo('shape')], depth = lfo('depth') / 100, ph = lfo('phase') / 360, rate = lfo('rate'), fade = lfo('fade') / 1000, span = lfoSpan();
    let d = '';
    for (let i = 0; i <= 520; i++) {
      const s = i / 520 * span;
      d += (i ? ' L' : 'M') + (i / 2) + ' ' + (32 - f(s * rate + ph) * 28 * depth * (fade > 0 ? Math.min(1, s / fade) : 1)).toFixed(1);
    }
    $('l-curve').setAttribute('d', d);
    say('l-read', span < 1 ? Math.round(span * 1000) + ' ms' : span.toFixed(1) + ' s');
  };
  for (let i = 1; i <= 4; i++) ['shape', 'rate', 'depth', 'phase', 'fade'].forEach((k) => P(`lfo${i}_${k}`).onChange(() => i === lfoN && drawLfo()));

  // ---------- where the newest note is, on the three pictures ----------
  // `n` is the plugin's "note" (meters), or null when nothing plays. `uses(group)` says whether the
  // note goes by the settings on screen (its layer may have its own filter, envelopes or LFOs).
  function drawNote(n, uses) {
    let e = '', l = '', f = '';
    if (n && uses('envs')) {
      const s = envShape(), v = clamp01(n.env[envN - 1]);
      let x;
      if (!n.down) x = s.x3 + (s.x4 - s.x3) * (1 - v / Math.max(0.001, s.s));
      else if (n.seconds < val(envId('attack'))) x = 3 + (s.x1 - 3) * v;
      else if (v > s.s + 0.004) x = s.x1 + (s.x2 - s.x1) * (1 - v) / Math.max(0.001, 1 - s.s);
      else x = s.x2 + HOLD / 2;
      e = dot(Math.max(s.x1 > 3 && n.down ? 3 : 0, Math.min(s.x4, x)), FLOOR - (FLOOR - TOP) * v);
    }
    if (n && uses('lfos')) {
      const total = lfoSpan() * lfo('rate'), run = Math.max(0, n.cycles[lfoN - 1] - lfo('phase') / 360);
      const shown = run <= total ? run : total - 1 + (run - total) % 1;      // then round and round the last cycle
      l = dot(clamp01(shown / total) * 260, 32 - n.lfo[lfoN - 1] * 28);
    }
    if (n && uses('filter')) {
      const hz = n.knobs.flt_cutoff, res = clamp01(n.knobs.flt_reso / 100);
      if (Math.abs(Math.log2(hz / val('flt_cutoff'))) > 0.03 || Math.abs(res * 100 - val('flt_reso')) > 1) f = filterPath(Math.max(20, Math.min(20000, hz)), res);
    }
    for (const [id, d] of [['e-live', e], ['l-live', l], ['f-live', f]]) if ($(id).getAttribute('d') !== d) $(id).setAttribute('d', d);
  }

  return {
    setEnv(n) { envN = n; drawEnv(); },
    setLfo(n) { lfoN = n; drawLfo(); },
    setPeaks(peaks) { $('w-path').setAttribute('d', peaks && peaks.length ? peaksPath(peaks) : ''); },
    setPlaceholderWave() { $('w-path').setAttribute('d', wavePath()); },
    setRegion(r) { region = { ...r }; drawWave(); },
    // Where the notes playing the shown sample are (fractions of the file): white lines on the waveform
    setPlayheads(positions) {
      $('w-heads').setAttribute('d', positions.map((p) => `M${(p * 1000).toFixed(1)} 0 V200`).join(' '));
    },
    drawNote,
    setDuration
  };
}
