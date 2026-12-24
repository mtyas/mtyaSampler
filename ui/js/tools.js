// Tools around samples and instruments:
//  * the sample editor's Find loop, Slices and Tempo
//  * the group mixer (Layers page), stored in the instrument as "mixer"
//  * Settings: sound quality, pitch bend and MPE, tuning, memory
//  * importing other samplers' instruments, one-file kits, and Resample

import { popover, modal, h } from './overlay.js';

const $ = (id) => document.getElementById(id);
const OUTPUTS = [['', 'As layers'], ['Main', 'Main'], ['Bus 2', 'Bus 2'], ['Bus 3', 'Bus 3'], ['Bus 4', 'Bus 4']];
const clone = (x) => JSON.parse(JSON.stringify(x));

export function setupTools(bridge, ui, regions, layers) {
  const target = () => [layers.current()?.id, regions.variation()];
  const entry = () => { const s = layers.current()?.samples?.[regions.variation()]; return s && typeof s === 'object' ? s : {}; };

  // A labelled slider row; `onInput` while moving, `onDone` when let go
  function slider(label, { min, max, step = 1, value, text, onInput, onDone }) {
    const out = h('span', { class: 'mono' });
    const range = h('input', { type: 'range', min, max, step, 'aria-label': label });
    const show = () => { out.textContent = text(+range.value); range.style.setProperty('--a', ((range.value - min) / (max - min) * 100) + '%'); };
    range.value = value;
    range.oninput = () => { show(); if (onInput) onInput(+range.value); };
    range.onchange = () => { if (onDone) onDone(+range.value); };
    show();
    return { row: h('div', { class: 'auto-thr' }, h('span', { class: 'meta' }, label), h('div', { class: 'amt' }, range), out), value: () => +range.value };
  }

  // ---------- Find loop ----------
  $('find-loop').onclick = async () => {
    const r = await ui.command('findLoop', ...target());
    if (r && r.ok && bridge.param('play_mode').getValue() !== 1) ui.toast(`${r.message}. Choose Loop to hear it.`);
  };

  // ---------- Slices ----------
  let sensitivity = 60, equal = 16;
  const sliceBtn = $('slice-btn');
  sliceBtn.onclick = () => popover(sliceBtn, 'Slices', (body) => {
    const n = () => (entry().slices || []).length;
    const count = h('span', { class: 'meta' });
    const show = () => { count.textContent = n() ? `${n()} slice${n() === 1 ? '' : 's'}, from the root key up` : '16 equal slices, from the root key up'; };
    const slice = async (...how) => {
      const r = await ui.command('slice', ...target(), ...how);
      show();
      if (r && r.ok && bridge.param('play_mode').getValue() !== 3) bridge.param('play_mode').setValue(3);
    };
    const sens = slider('Sensitivity', { min: 0, max: 100, value: sensitivity, text: (v) => v + ' %', onInput: (v) => { sensitivity = v; }, onDone: () => slice('transients', sensitivity) });
    const num = h('input', { type: 'number', min: 2, max: 128, value: equal, 'aria-label': 'Number of equal slices', class: 'num' });
    const midi = h('button', { class: 'btn', title: 'Drag into your DAW: one note per slice, in the original rhythm' }, 'Drag MIDI');
    midi.onpointerdown = (e) => { e.preventDefault(); ui.command('sliceMidi', ...target(), 'drag'); };
    show();
    body.append(
      h('p', { class: 'meta pop-empty' }, 'A slice at every hit. In Slice mode, drag the dashed lines to move them; double-click to add or remove one.'),
      sens.row,
      h('div', { class: 'pop-foot' },
        h('button', { class: 'btn', onclick: () => slice('transients', sensitivity) }, 'Find hits'),
        h('button', { class: 'btn', onclick: () => { equal = Math.max(2, Math.min(128, Math.round(+num.value) || 16)); num.value = equal; slice('equal', equal); } }, 'Equal'), num,
        h('button', { class: 'btn', onclick: () => slice('clear') }, 'Reset')),
      h('div', { class: 'pop-foot' }, count, midi,
        h('button', { class: 'btn', onclick: () => ui.command('sliceMidi', ...target(), 'save') }, 'Save MIDI')));
  }, { width: 400 });

  // ---------- Tempo ----------
  let strength = 100;
  const tempoBtn = $('tempo-btn');
  tempoBtn.onclick = () => popover(tempoBtn, 'Tempo', (body) => {
    const bpm = h('input', { type: 'number', min: 0, max: 999, step: 0.01, 'aria-label': 'Tempo of the sample (BPM)', class: 'num wide' });
    const state = h('span', { class: 'meta' });
    const show = () => {
      bpm.value = entry().bpm ? Math.round(entry().bpm * 100) / 100 : '';
      state.textContent = (entry().warp || []).length ? 'Warped: slices sit on the grid' : 'Not warped';
    };
    const run = async (...how) => { await ui.command('tempo', ...target(), ...how); show(); };
    bpm.onchange = () => run('set', +bpm.value || 0);
    const pull = slider('Strength', { min: 0, max: 100, value: strength, text: (v) => v + ' %', onInput: (v) => { strength = v; } });
    show();
    body.append(
      h('p', { class: 'meta pop-empty' }, 'With Sync on, the sample plays at the project tempo. Use Stretch or Formant to keep its pitch.'),
      h('div', { class: 'pop-foot' }, h('span', { class: 'meta' }, 'Sample tempo (BPM)'), bpm, h('button', { class: 'btn', title: 'From the length between S and E', onclick: () => run('guess') }, 'Detect')),
      pull.row,
      h('div', { class: 'pop-foot' }, state,
        h('button', { class: 'btn', title: 'Move every slice to the nearest 16th note', onclick: () => run('warp', strength) }, 'Warp to grid'),
        h('button', { class: 'btn', onclick: () => run('straight') }, 'Unwarp')));
    if (!entry().bpm) bridge.command('tempo', ...target(), 'guess').then(show);
  }, { width: 400 });

  // ---------- group mixer ----------
  const mixerBtn = $('mixer-btn');
  mixerBtn.onclick = () => popover(mixerBtn, 'Group mixer', (body) => {
    const groups = [...new Set((bridge.getInstrument().layers || []).map((l) => l.group || ''))];
    if (!groups.length) { body.append(h('p', { class: 'meta pop-empty' }, 'No layers yet.')); return; }
    const mixer = clone(bridge.getInstrument().mixer || {});
    let timer = 0;
    const save = () => {
      clearTimeout(timer);
      timer = setTimeout(() => { const inst = clone(bridge.getInstrument()); inst.mixer = clone(mixer); bridge.setInstrument(inst); }, 60);
    };
    const list = h('div', { class: 'mixer' });
    for (const g of groups) {
      const key = g || '-', m = () => (mixer[key] ||= {});
      const cur = mixer[key] || {};
      const vol = slider('Volume', { min: -60, max: 12, step: 0.5, value: cur.volume ?? 0, text: (v) => (v <= -60 ? '−∞' : v.toFixed(1)) + ' dB', onInput: (v) => { m().volume = v; save(); } });
      const pan = slider('Pan', { min: -50, max: 50, value: cur.pan ?? 0, text: (v) => (v === 0 ? 'C' : v < 0 ? 'L' + -v : 'R' + v), onInput: (v) => { m().pan = v; save(); } });
      const flag = (name, label, title) => {
        const b = h('button', { class: 'toggle', 'aria-pressed': String(!!cur[name]), title }, label);
        b.onclick = () => { m()[name] = !m()[name]; b.setAttribute('aria-pressed', String(m()[name])); save(); };
        return b;
      };
      const out = h('select', { 'aria-label': `Output of ${g || 'no group'}`, title: 'Output' }, OUTPUTS.map(([v, text]) => h('option', { value: v }, text)));
      out.value = cur.output || '';
      out.onchange = () => { m().output = out.value; save(); };
      list.append(h('div', { class: 'mix-row' },
        h('div', { class: 'mix-name' }, h('b', {}, g || 'No group'), out, flag('muted', 'M', 'Mute this group'), flag('solo', 'S', 'Hear only the soloed groups')), vol.row, pan.row));
    }
    body.append(h('p', { class: 'meta pop-empty' }, 'Blend mic positions or parts: one channel per layer group.'), list);
  }, { width: 380 });

  // ---------- settings ----------
  const panel = $('settings-panel');
  let settings = null, settingsOpen = false;
  async function readSettings() {
    settings = await bridge.command('getSettings');
    $('set-mpe').checked = !!settings.mpe;
    $('set-bend').value = settings.bendRange;
    $('set-mpe-range').value = settings.mpeRange;
    $('set-mpe-range').disabled = !settings.mpe;
    $('set-memory').value = settings.memoryMB;
    const sel = $('set-tuning');
    const known = ['Standard', ...(settings.scales || [])];
    sel.innerHTML = '';
    known.forEach((n) => sel.append(h('option', { value: n }, n)));
    const name = settings.tuningName || 'Standard';
    if (!known.includes(name)) sel.append(h('option', { value: name }, name));
    sel.value = name;
    $('set-mts').checked = !!settings.followsMts;
    $('mts-state').textContent = settings.mtsConnected ? 'Connected' : 'No tuning source found';
  }
  const write = () => bridge.command('setSettings', JSON.stringify({
    ...settings, mpe: $('set-mpe').checked, bendRange: +$('set-bend').value, mpeRange: +$('set-mpe-range').value, memoryMB: +$('set-memory').value
  })).then(readSettings);
  ['set-mpe', 'set-bend', 'set-mpe-range', 'set-memory'].forEach((id) => { $(id).onchange = write; });
  $('set-tuning').onchange = async () => { const v = $('set-tuning').value; await ui.command('tuning', v === 'Standard' ? 'standard' : v); readSettings(); };
  $('set-mts').onchange = async () => { await bridge.command('tuning', 'mts', $('set-mts').checked); readSettings(); };
  $('load-scala').onclick = async () => { await ui.command('loadTuning'); readSettings(); };
  $('settings-btn').onclick = async () => {
    await readSettings();
    panel.hidden = false;
    settingsOpen = true;
    modal('Settings', (body) => body.append(panel), { width: 560 });
  };

  // ---------- instruments and kits ----------
  async function importInstrument() {
    ui.toast('Choose an SFZ, DecentSampler, SoundFont 2 or mtyaSampler kit file');
    const r = await ui.command('importInstrument');
    if (!r || !r.choices) return;
    modal('Choose a sound', (body, api) => {
      const list = h('div', { class: 'choice-list' });
      const fill = (text) => {
        list.innerHTML = '';
        r.choices.forEach((name, i) => {
          if (!name.toLowerCase().includes(text.toLowerCase())) return;
          list.append(h('button', { class: 'choice', onclick: async () => { api.close(); ui.toast(`Importing ${name}…`); await ui.command('importChoice', r.path, i); } }, name));
        });
      };
      const search = h('input', { type: 'search', placeholder: `Search ${r.choices.length} sounds`, 'aria-label': 'Search sounds', class: 'choice-search' });
      search.oninput = () => fill(search.value);
      fill('');
      body.append(search, list);
    }, { width: 460 });
  }
  $('import-inst').onclick = importInstrument;
  $('export-kit').onclick = () => ui.command('exportKit');

  // ---------- Resample ----------
  const res = $('resample');
  res.onclick = () => ui.command('resample');

  bridge.onMeters((m) => {
    if (m.resampling !== undefined) {
      const on = m.resampling >= 0;
      res.classList.toggle('rec', on);
      res.setAttribute('aria-pressed', String(on));
      res.lastChild.textContent = on ? `Stop ${m.resampling.toFixed(1)} s` : 'Rec output';
    }
    if (settingsOpen && panel.isConnected && m.memory !== undefined)
      $('memory-state').textContent = `${m.memory < 100 ? m.memory.toFixed(1) : Math.round(m.memory)} MB of long samples in memory` + (m.gaps ? `, ${m.gaps} gaps from a slow disk` : ', no gaps');
  });

  return { importInstrument };
}
