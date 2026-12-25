// Modulation routing: which targets each envelope, LFO, macro and controller moves.
// Two lists of routes, both { source, target, amount } with amount −100…100:
//  * All layers: the instrument's "modRoutes". Targets are voice targets (below, moved per note) or
//    "param:<id>" for any float parameter. Envelopes, LFOs, velocity and key moving a parameter (a knob
//    shared by all notes) follow the newest note.
//  * This layer: a layer's own "modRoutes", voice targets only, on top of the instrument's.
// "LFO 1" / "Env 2" mean the playing layer's own modulators when it has them (Layer switch in the LFO /
// Env panels), otherwise the instrument's; "Common LFO 1" / "Common Env 2" are always the instrument's.
// The engine side is Source/InstrumentMap.* (parseRoutes) and Source/SamplerEngine.cpp.

import { popover, modal, h } from './overlay.js';
import { toNorm, fromNorm } from './bridge.js';
import { fmt, parseValue, setReach } from './controls.js';

export const SOURCES = [
  ['env1', 'Env 1 (Amp)'], ['env2', 'Env 2 (Filter)'], ['env3', 'Env 3 (Mod)'],
  ['lfo1', 'LFO 1'], ['lfo2', 'LFO 2'], ['lfo3', 'LFO 3'], ['lfo4', 'LFO 4'],
  ['clfo1', 'Common LFO 1'], ['clfo2', 'Common LFO 2'], ['clfo3', 'Common LFO 3'], ['clfo4', 'Common LFO 4'],
  ['cenv2', 'Common Env 2'], ['cenv3', 'Common Env 3'],
  ['macro1', 'Macro 1'], ['macro2', 'Macro 2'], ['macro3', 'Macro 3'], ['macro4', 'Macro 4'],
  ['modwheel', 'Mod wheel'], ['aftertouch', 'Aftertouch'], ['velocity', 'Velocity'],
  ['notepressure', 'Note pressure (MPE, poly aftertouch)'], ['noteslide', 'Note slide (MPE, CC 74)'], ['key', 'Key track (pitch, from C3)']
];
const GLOBAL = new Set(['macro1', 'macro2', 'macro3', 'macro4', 'modwheel', 'aftertouch']);

// What 100 % means for each voice target (same as the engine)
export const VOICE_TARGETS = [
  ['pitch', 'Pitch', '±24 st'], ['volume', 'Volume', '±100 %'], ['pan', 'Pan', 'L…R'],
  ['cutoff', 'Cutoff', '±6 oct'], ['reso', 'Resonance', '±100 %'], ['drive', 'Drive', '±24 dB'],
  ['grain_pos', 'Grain Pos', '±region'], ['grain_size', 'Grain Size', '×¼…×4'], ['grain_density', 'Grain Density', '×¼…×4'],
  ['grain_spray', 'Grain Spray', '±100 %'], ['grain_pitchrnd', 'Grain Pitch Rnd', '±12 st'], ['start', 'Sample Start', '+region']
];

// Used when an instrument has no "modRoutes" (keep in step with defaultModRoutes() in InstrumentMap.cpp)
export const DEFAULT_ROUTES = [
  { source: 'env3', target: 'grain_size', amount: 50 },
  { source: 'lfo1', target: 'grain_pos', amount: 50 },
  { source: 'lfo2', target: 'pan', amount: 100 },
  { source: 'lfo3', target: 'cutoff', amount: 50 },
  { source: 'lfo4', target: 'grain_spray', amount: 100 },
  { source: 'macro1', target: 'grain_density', amount: 40 },
  { source: 'macro1', target: 'grain_spray', amount: 30 },
  { source: 'macro2', target: 'param:lfo1_rate', amount: 30 },
  { source: 'macro2', target: 'param:lfo1_depth', amount: 40 },
  { source: 'macro3', target: 'param:fx_reverb_mix', amount: 30 },
  { source: 'macro3', target: 'param:fx_delay_mix', amount: 20 },
  { source: 'macro4', target: 'drive', amount: 40 },
  { source: 'macro4', target: 'param:fx_sat_drive', amount: 40 }
];

// The knobs that voice targets move: `apply(value, m)` is the knob with the target at m (1 = 100 %), the
// same maths as SamplerEngine::updateModulation
const add = (span) => (v, m) => v + m * span, times = (octaves) => (v, m) => v * Math.pow(2, m * octaves);
export const reachMaths = {
  flt_cutoff: { target: 'cutoff', apply: times(6) }, flt_reso: { target: 'reso', apply: add(100) }, flt_drive: { target: 'drive', apply: add(24) },
  grn_pos: { target: 'grain_pos', apply: add(100) }, grn_size: { target: 'grain_size', apply: times(2) }, grn_density: { target: 'grain_density', apply: times(2) },
  grn_spray: { target: 'grain_spray', apply: add(100) }, grn_pitchrnd: { target: 'grain_pitchrnd', apply: add(12) },
  tune: { target: 'pitch', apply: add(24) }, region_start: { target: 'start', apply: add(100) }
};

const clone = (o) => JSON.parse(JSON.stringify(o));

// ctx.layer(): the selected layer (set by main.js once the Layers page exists)
export function setupModMatrix(bridge, ctx = { layer: () => null }) {
  const floatParams = bridge.spec.params.filter((p) => p.type === 'float' && !/^macro\d$/.test(p.id));
  const sourceLabel = (id) => {
    const m = /^macro(\d)$/.exec(id);
    if (m) return 'Macro ' + m[1] + ' (' + (bridge.param(id).spec.label ?? '') + ')';
    return (SOURCES.find(([s]) => s === id) || [id, id])[1];
  };
  const targetLabel = (t) => {
    if (t.startsWith('param:')) {
      const p = bridge.spec.params.find((x) => x.id === t.slice(6));
      return p ? p.name : t.slice(6);
    }
    return (VOICE_TARGETS.find(([id]) => id === t) || [t, t])[1];
  };

  // scope: 'all' (the instrument's routes) or 'layer' (the selected layer's own)
  const layer = () => ctx.layer();
  const routes = (scope) => {
    const inst = bridge.getInstrument();
    if (scope === 'layer') return clone((layer() && layer().modRoutes) || []);
    return clone(inst.modRoutes ?? DEFAULT_ROUTES);
  };
  async function save(scope, next) {
    const inst = clone(bridge.getInstrument());
    if (scope === 'layer') {
      const l = inst.layers.find((x) => layer() && x.id === layer().id);
      if (!l) return;
      l.modRoutes = next;
    } else inst.modRoutes = next;
    await bridge.setInstrument(inst);
  }
  const listeners = new Set();
  bridge.onInstrument(() => listeners.forEach((f) => f()));

  // ---------- one row: target + amount ----------
  function targetSelect(source, value, onChange, scope) {
    const sel = h('select', { 'aria-label': 'Target' });
    const voice = h('optgroup', { label: 'Voice (each note)' });
    VOICE_TARGETS.forEach(([id, label, range]) => voice.append(h('option', { value: id }, `${label}  (${range})`)));
    sel.append(voice);
    if (scope !== 'layer') {
      // Any knob (float parameter), grouped like the UI. Not for a layer's own routes: knobs are shared.
      const groups = new Map();
      floatParams.forEach((p) => { if (!groups.has(p.group)) groups.set(p.group, []); groups.get(p.group).push(p); });
      groups.forEach((list, g) => {
        const og = h('optgroup', { label: g + ' parameters' });
        list.forEach((p) => og.append(h('option', { value: 'param:' + p.id }, p.name)));
        sel.append(og);
      });
    }
    sel.value = value;
    sel.onchange = () => onChange(sel.value);
    return sel;
  }

  function amountControl(value, onChange) {
    const wrap = h('div', { class: 'amt' });
    const range = h('input', { type: 'range', min: -100, max: 100, step: 1, 'aria-label': 'Amount' });
    const num = h('input', { type: 'text', inputmode: 'decimal', class: 'amt-num', 'aria-label': 'Amount %' });
    const show = (v) => { range.value = v; num.value = (v > 0 ? '+' : '') + v; range.style.setProperty('--a', ((v + 100) / 2) + '%'); };
    show(value);
    range.oninput = () => show(+range.value);
    range.onchange = () => onChange(+range.value);
    range.ondblclick = () => { show(0); onChange(0); };
    num.onchange = () => {
      const v = Math.max(-100, Math.min(100, Math.round(parseFloat(num.value))));
      if (Number.isNaN(v)) { show(+range.value); return; }
      show(v); onChange(v);
    };
    wrap.append(range, num);
    return wrap;
  }

  // ---------- popover for one source: both lists ----------
  function openSource(anchor, source) {
    popover(anchor, sourceLabel(source) + ' targets', (body, api) => {
      const section = (scope, title, note) => {
        const box = h('div', { class: 'route-sec' }, h('div', { class: 'route-sec-head' }, h('b', {}, title), h('span', { class: 'meta' }, note)));
        const all = routes(scope);
        const mine = all.map((r, i) => [r, i]).filter(([r]) => r.source === source);
        if (!mine.length) box.append(h('p', { class: 'meta pop-empty' }, 'Nothing assigned.'));
        mine.forEach(([r, i]) => {
          box.append(h('div', { class: 'route' },
            targetSelect(source, r.target, (t) => { all[i].target = t; save(scope, all); }, scope),
            amountControl(r.amount, (v) => { all[i].amount = v; save(scope, all); }),
            h('button', { class: 'icon-btn', 'aria-label': 'Remove ' + targetLabel(r.target), onclick: () => { all.splice(i, 1); save(scope, all).then(render); } }, '×')));
        });
        const used = new Set(mine.map(([r]) => r.target));
        const next = VOICE_TARGETS.map(([id]) => id).find((id) => !used.has(id)) ?? 'pitch';
        box.append(h('button', { class: 'btn small add-route', onclick: () => { all.push({ source, target: next, amount: 50 }); save(scope, all).then(() => { render(); api.place(); }); } }, '+ Add target'));
        return box;
      };
      const render = () => {
        body.innerHTML = '';
        body.append(section('all', 'All layers', GLOBAL.has(source) ? 'Same for every note' : 'Voice targets move each note; knobs follow the newest note'));
        const l = layer();
        if (l) body.append(section('layer', 'This layer · ' + l.name, 'Only this layer, voice targets'));
      };
      render();
    }, { width: 420 });
  }

  // ---------- popover for one knob (right-click): its value, and what moves it ----------
  function openControl(anchor, p) {
    const s = p.spec, voice = reachMaths[s.id]?.target, whole = floatParams.some((x) => x.id === s.id) ? 'param:' + s.id : null;
    popover(anchor, s.name, (body, api) => {
      const value = h('input', { type: 'text', class: 'num wide', 'aria-label': s.name + ' value' });
      const set = (v) => { p.begin(); p.setValue(v); p.end(); value.value = fmt(s, p.getValue()); };
      value.value = fmt(s, p.getValue());
      value.onchange = () => { const v = parseValue(s, value.value, p.getValue()); if (v === null) value.value = fmt(s, p.getValue()); else set(v); };
      value.onkeydown = (e) => { if (e.key === 'Enter') { value.onchange(); api.close(); } };
      const rows = h('div', { class: 'route-secs' });
      body.append(h('div', { class: 'pop-foot' }, value,
        h('button', { class: 'btn plain', onclick: () => set(s.default) }, 'Default: ' + fmt(s, s.default)), h('span', { class: 'meta' })), rows);
      const macro = /^macro\d$/.test(s.id);
      if (macro) rows.append(h('button', { class: 'btn', onclick: () => { api.close(); openSource(anchor, s.id); } }, 'Choose what it moves…'));
      if (!voice && !whole) { value.select(); return; }
      const section = (scope, title, note) => {
        const box = h('div', { class: 'route-sec' }, h('div', { class: 'route-sec-head' }, h('b', {}, title), h('span', { class: 'meta' }, note)));
        const all = routes(scope), mine = all.map((r, i) => [r, i]).filter(([r]) => r.target === voice || r.target === whole);
        mine.forEach(([r, i]) => {
          const src = h('select', { 'aria-label': 'Source' });
          SOURCES.forEach(([id]) => src.append(h('option', { value: id }, sourceLabel(id))));
          src.value = r.source;
          src.onchange = () => { all[i].source = src.value; save(scope, all); };
          box.append(h('div', { class: 'route' }, src,
            amountControl(r.amount, (v) => { all[i].amount = v; save(scope, all); }),
            h('button', { class: 'icon-btn', 'aria-label': 'Remove ' + sourceLabel(r.source), onclick: () => { all.splice(i, 1); save(scope, all).then(render); } }, '×')));
        });
        const used = new Set(mine.map(([r]) => r.source)), next = ['lfo1', 'lfo2', 'env3', 'modwheel', 'velocity', 'macro1'].find((x) => !used.has(x)) ?? 'lfo1';
        box.append(h('button', { class: 'btn small add-route', onclick: () => { all.push({ source: next, target: voice ?? whole, amount: 25 }); save(scope, all).then(() => { render(); api.place(); }); } }, '+ Add modulation'));
        return box;
      };
      const render = () => {
        rows.innerHTML = '';
        rows.append(section('all', 'Moved by', voice ? 'Each note on its own' : 'The same for every note'));
        if (voice && layer()) rows.append(section('layer', 'This layer · ' + layer().name, 'Only this layer'));
      };
      render();
      value.select();
    }, { width: 420 });
  }

  // ---------- how far modulation can take each knob (the thin outer arc) ----------
  function drawReach() {
    const all = routes('all'), own = routes('layer');
    // What a source can do, as [least, most]
    const span = (source) => {
      const m = /^(c?)lfo(\d)$/.exec(source);
      if (m) { const d = (m[1] ? bridge.globalParam(`lfo${m[2]}_depth`) : bridge.param(`lfo${m[2]}_depth`)).getValue() / 100; return [-d, d]; }
      if (/^macro\d$/.test(source)) { const v = bridge.param(source).getValue() / 100; return [v, v]; }
      return source === 'key' ? [-0.6, 0.6] : [0, 1];
    };
    const sum = (list, target) => list.filter((r) => r.target === target).reduce(([lo, hi], r) => {
      const [a, b] = span(r.source).map((x) => x * r.amount / 100);
      return [lo + Math.min(a, b), hi + Math.max(a, b)];
    }, [0, 0]);
    const unit = (x) => Math.max(0, Math.min(1, x));
    const ids = new Set([...floatParams.map((p) => p.id), 'region_start']);
    for (const id of ids) {
      const maths = reachMaths[id], p = id === 'region_start' ? null : bridge.param(id);
      const scoped = p && p.owner && p.owner();                       // a layer's own knob: shared routes don't reach it
      const [pl, ph] = p && !scoped ? sum(all, 'param:' + id) : [0, 0];
      const voice = maths ? sum([...all, ...own], maths.target) : [0, 0];
      if (id === 'flt_cutoff') { const e = bridge.param('flt_envamt').getValue() / 100; voice[0] += Math.min(0, e); voice[1] += Math.max(0, e); }
      if (!p || (Math.abs(pl) + Math.abs(ph) + Math.abs(voice[0]) + Math.abs(voice[1]) < 0.004)) { setReach(id, null); continue; }
      const n = p.getNorm();
      const end = (o, v) => { const x = unit(n + o); return maths && v ? toNorm(p.spec, maths.apply(fromNorm({ ...p.spec, step: 0 }, x), v)) : x; };
      const lo = Math.min(n, end(pl, voice[0])), hi = Math.max(n, end(ph, voice[1]));
      setReach(id, hi - lo < 0.006 ? null : [lo.toFixed(3), hi.toFixed(3)].map(Number));
    }
  }
  let reachDue = false;
  const reachSoon = () => { if (!reachDue) { reachDue = true; setTimeout(() => { reachDue = false; drawReach(); }, 30); } };
  bridge.spec.params.forEach((p) => { if (p.type === 'float') bridge.param(p.id).onChange(reachSoon); });

  // ---------- the whole matrix ----------
  function openMatrix() {
    let scope = 'all';
    modal('Modulation matrix', (body) => {
      const render = () => {
        body.innerHTML = '';
        const l = layer();
        const tabs = h('div', { class: 'seg', role: 'group', 'aria-label': 'Which routes' },
          h('button', { 'aria-pressed': String(scope === 'all'), onclick: () => { scope = 'all'; render(); } }, 'All layers'),
          h('button', { 'aria-pressed': String(scope === 'layer'), disabled: !l, onclick: () => { scope = 'layer'; render(); } }, l ? 'This layer · ' + l.name : 'This layer'));
        const all = routes(scope);
        const table = h('div', { class: 'matrix' });
        table.append(h('div', { class: 'matrix-row head' }, h('span', {}, 'Source'), h('span', {}, 'Target'), h('span', {}, 'Amount'), h('span')));
        all.forEach((r, i) => {
          const src = h('select', { 'aria-label': 'Source' });
          SOURCES.forEach(([id]) => src.append(h('option', { value: id }, sourceLabel(id))));
          src.value = r.source;
          src.onchange = () => { all[i].source = src.value; save(scope, all).then(render); };
          table.append(h('div', { class: 'matrix-row' }, src,
            targetSelect(r.source, r.target, (t) => { all[i].target = t; save(scope, all); }, scope),
            amountControl(r.amount, (v) => { all[i].amount = v; save(scope, all); }),
            h('button', { class: 'icon-btn', 'aria-label': 'Remove route', onclick: () => { all.splice(i, 1); save(scope, all).then(render); } }, '×')));
        });
        if (!all.length) table.append(h('p', { class: 'meta pop-empty' }, scope === 'layer' ? 'No routes for this layer: it uses the "All layers" routes only.' : 'No routes: nothing is modulated.'));
        body.append(h('div', { class: 'pop-foot' }, tabs,
          h('span', { class: 'meta' }, scope === 'layer' ? 'Added to the "All layers" routes, for this layer only' : "LFO = the layer's own, if it has one. Common LFO = the instrument's")),
          table,
          h('div', { class: 'pop-foot' },
            h('button', { class: 'btn', onclick: () => { all.push({ source: scope === 'layer' ? 'lfo1' : 'modwheel', target: 'cutoff', amount: 50 }); save(scope, all).then(render); } }, '+ Add route'),
            scope === 'all' ? h('button', { class: 'btn', onclick: () => save('all', clone(DEFAULT_ROUTES)).then(render) }, 'Reset to defaults') : null,
            h('span', { class: 'meta' }, 'Double-click an amount to zero it')));
      };
      render();
    }, { width: 780 });
  }

  // Short text for a tag: "→ Grain Pos +50%", "→ 3 targets" or "+ Assign" (both lists)
  function summary(source) {
    const mine = [...routes('all'), ...routes('layer')].filter((r) => r.source === source);
    if (!mine.length) return '+ Assign';
    if (mine.length === 1) return '→ ' + targetLabel(mine[0].target) + ' ' + (mine[0].amount > 0 ? '+' : '') + mine[0].amount + '%';
    return '→ ' + mine.length + ' targets';
  }

  // ---------- wire the panels ----------
  let envN = 1, lfoN = 1;
  const envTag = document.getElementById('env-tag'), lfoTag = document.getElementById('lfo-dest');
  const macroBtns = [...document.querySelectorAll('#macro-routes [data-macro]')];
  function refresh() {
    envTag.textContent = summary('env' + envN);
    envTag.title = 'Choose what Env ' + envN + ' modulates' + (envN === 1 ? ' (it always shapes the level too)' : envN === 2 ? ' (it also moves the cutoff through Env Amt)' : '');
    lfoTag.textContent = summary('lfo' + lfoN);
    lfoTag.title = 'Choose what LFO ' + lfoN + ' modulates';
    reachSoon();
    macroBtns.forEach((b) => { b.textContent = summary('macro' + b.dataset.macro); b.title = 'Choose what ' + sourceLabel('macro' + b.dataset.macro) + ' controls'; });
  }
  envTag.onclick = () => openSource(envTag, 'env' + envN);
  lfoTag.onclick = () => openSource(lfoTag, 'lfo' + lfoN);
  macroBtns.forEach((b) => { b.onclick = () => openSource(b, 'macro' + b.dataset.macro); });
  document.getElementById('open-matrix').onclick = openMatrix;
  listeners.add(refresh);
  refresh();

  return {
    setEnv(n) { envN = n; refresh(); },
    setLfo(n) { lfoN = n; refresh(); },
    refresh,
    openControl,
    openMatrix
  };
}
