// Bridge between the UI and the plugin.
//
// Inside the plugin, JUCE's WebBrowserComponent injects window.__JUCE__ and we use JUCE's own
// frontend library (copied to js/juce/ by CMake from JUCE/modules/juce_gui_extra/native/javascript).
// Parameters are bound through WebSliderRelay / WebToggleButtonRelay / WebComboBoxRelay on the C++ side,
// one relay per parameter id in params.json.
//
// In a normal browser (python -m http.server, see README) there is no __JUCE__, so a mock keeps
// all values locally. That lets the UI be developed and tested without building the plugin.

const clamp01 = (x) => Math.max(0, Math.min(1, x));

// Same maths as juce::NormalisableRange (non-symmetric skew).
export function toNorm(spec, v) {
  if (spec.type === 'bool') return v ? 1 : 0;
  if (spec.type === 'choice') return spec.choices.length > 1 ? v / (spec.choices.length - 1) : 0;
  const p = clamp01((v - spec.min) / (spec.max - spec.min));
  return spec.skew && spec.skew !== 1 ? Math.pow(p, spec.skew) : p;
}
export function fromNorm(spec, n) {
  n = clamp01(n);
  if (spec.type === 'bool') return n >= 0.5;
  if (spec.type === 'choice') return Math.round(n * (spec.choices.length - 1));
  const p = spec.skew && spec.skew !== 1 ? Math.pow(n, 1 / spec.skew) : n;
  let v = spec.min + (spec.max - spec.min) * p;
  if (spec.step) v = Math.round(v / spec.step) * spec.step;
  return Math.max(spec.min, Math.min(spec.max, v));
}

class Emitter {
  constructor() { this.fns = new Set(); }
  on(fn) { this.fns.add(fn); return () => this.fns.delete(fn); }
  emit(...a) { this.fns.forEach((f) => f(...a)); }
}

// Fires with a parameter id just before the page changes it (not for changes from the host), "*" before a preset loads,
// "" when the page is about to write the instrument
const editEv = new Emitter();

// ---------- parameter wrappers ----------
class MockParam {
  constructor(spec) { this.spec = spec; this.value = spec.default; this.ev = new Emitter(); }
  getValue() { return this.value; }
  getNorm() { return toNorm(this.spec, this.value); }
  setNorm(n) { this.setValue(fromNorm(this.spec, n)); }
  setValue(v) { if (v === this.value) return; editEv.emit(this.spec.id); this.value = v; this.ev.emit(v); }
  begin() {} end() {}
  onChange(fn) { return this.ev.on(fn); }
}

class JuceParam {
  constructor(spec, Juce) {
    this.spec = spec;
    if (spec.type === 'bool') this.state = Juce.getToggleState(spec.id);
    else if (spec.type === 'choice') this.state = Juce.getComboBoxState(spec.id);
    else this.state = Juce.getSliderState(spec.id);
  }
  getValue() {
    const s = this.state;
    if (this.spec.type === 'bool') return s.getValue();
    if (this.spec.type === 'choice') return s.getChoiceIndex();
    return s.getScaledValue();
  }
  getNorm() {
    if (this.spec.type === 'float') return this.state.getNormalisedValue();
    return toNorm(this.spec, this.getValue());
  }
  setNorm(n) {
    if (this.spec.type === 'float') { editEv.emit(this.spec.id); this.state.setNormalisedValue(clamp01(n)); }
    else this.setValue(fromNorm(this.spec, n));
  }
  setValue(v) {
    const s = this.state;
    editEv.emit(this.spec.id);
    if (this.spec.type === 'bool') s.setValue(!!v);
    else if (this.spec.type === 'choice') s.setChoiceIndex(v);
    else s.setNormalisedValue(toNorm(this.spec, v));
  }
  begin() { if (this.spec.type === 'float') this.state.sliderDragStarted(); }
  end() { if (this.spec.type === 'float') this.state.sliderDragEnded(); }
  onChange(fn) {
    const id = this.state.valueChangedEvent.addListener(() => fn(this.getValue()));
    return () => this.state.valueChangedEvent.removeListener(id);
  }
}

// ---------- per-layer settings ----------
// These knobs can belong to the selected layer instead of the instrument, in four groups, each stored on
// the layer as { own: true, <id>: value }: "engine" (sample + granular), "filter", "envs" and "lfos".
// bridge.param(id) returns this wrapper for them, so every control and display follows the selected
// layer without knowing about it. The layer's values are saved in the instrument.
export const ENGINE_IDS = ['play_mode', 'stretch_mode', 'time_speed', 'formant', 'tune', 'fine', 'loop_xfade',
  'grn_pos', 'grn_size', 'grn_density', 'grn_spray', 'grn_pitchrnd', 'grn_freeze', 'tempo_sync'];
const ADSR = ['attack', 'decay', 'sustain', 'release'], LFO = ['shape', 'rate', 'depth', 'phase', 'fade'];
export const LAYER_GROUPS = {
  engine: ENGINE_IDS,
  filter: ['flt_type', 'flt_cutoff', 'flt_reso', 'flt_drive', 'flt_envamt'],
  envs: [1, 2, 3].flatMap((n) => ADSR.map((k) => `env${n}_${k}`)),
  lfos: [1, 2, 3, 4].flatMap((n) => LFO.map((k) => `lfo${n}_${k}`))
};

class ScopedParam {
  constructor(spec, global, scope, group) { this.spec = spec; this.global = global; this.scope = scope; this.group = group; this.ev = new Emitter(); }
  owner() { const l = this.scope.layer(); return l && l[this.group] && l[this.group].own ? l : null; }
  getValue() {
    const l = this.owner();
    if (!l) return this.global.getValue();
    const v = l[this.group][this.spec.id];
    return v === undefined ? this.global.getValue() : v;
  }
  getNorm() { return this.owner() ? toNorm(this.spec, this.getValue()) : this.global.getNorm(); }
  setNorm(n) { if (this.owner()) this.setValue(fromNorm(this.spec, n)); else this.global.setNorm(n); }
  setValue(v) {
    const l = this.owner();
    if (!l) { this.global.setValue(v); return; }
    if (l[this.group][this.spec.id] === v) return;
    l[this.group][this.spec.id] = v;
    this.scope.changed();
    this.ev.emit(v);
  }
  begin() { if (!this.owner()) this.global.begin(); }
  end() { if (!this.owner()) this.global.end(); }
  onChange(fn) {
    const a = this.ev.on(fn);
    const b = this.global.onChange((v) => { if (!this.owner()) fn(v); });
    return () => { a(); b(); };
  }
  refresh() { this.ev.emit(this.getValue()); }
}

// ---------- bridge ----------
export async function createBridge() {
  const spec = await (await fetch('params.json')).json();
  const inPlugin = typeof window.__JUCE__ !== 'undefined';
  let Juce = null;
  if (inPlugin) Juce = await import('./juce/index.js');

  const params = new Map();
  for (const s of spec.params) params.set(s.id, inPlugin ? new JuceParam(s, Juce) : new MockParam(s));

  // Per-layer engine settings: the scope says which layer is selected and saves its edits
  let scopeLayer = () => null;
  // Edits that wait a moment for the next one before they are written. flushEdits() writes them now
  const waiting = new Map();
  const delayed = (fn, ms) => () => {
    editEv.emit('');
    clearTimeout(waiting.get(fn));
    waiting.set(fn, setTimeout(() => { waiting.delete(fn); fn(); }, ms));
  };
  async function flushEdits() {
    const now = [...waiting];
    waiting.clear();
    for (const [fn, timer] of now) { clearTimeout(timer); await fn(); }
    await lastWrite;
  }
  let lastWrite = null;
  const scope = {
    layer: () => scopeLayer(),
    changed: delayed(() => api.setInstrument(JSON.parse(JSON.stringify(instrument))), 120)
  };
  const scoped = new Map();
  for (const [group, ids] of Object.entries(LAYER_GROUPS))
    for (const id of ids) if (params.has(id)) scoped.set(id, new ScopedParam(params.get(id).spec, params.get(id), scope, group));

  const layersEv = new Emitter();
  const recStateEv = new Emitter();
  const recTakeEv = new Emitter();
  let mockRec = null, mockResample = false, resampled = 0;
  const meterEv = new Emitter();
  const presetEv = new Emitter();
  let instrument = null;   // { version, velocityCurve, layers: [...] }
  let writesInFlight = 0, refetchAfterWrites = false;
  const mockHeld = new Map();   // preview: note → { start, vel }

  const native = (name) => (Juce ? Juce.getNativeFunction(name) : null);

  async function loadInstrument() {
    if (inPlugin) instrument = JSON.parse(await native('getInstrument')());
    else instrument = await (await fetch('demo-layers.json')).json();
    return instrument;
  }

  if (inPlugin) {
    // C++ emits these with WebBrowserComponent::emitEventIfBrowserIsVisible
    window.__JUCE__.backend.addEventListener('instrumentChanged', (json) => {
      // While one of our own edits is on its way, a notice from the plugin may describe an older
      // state: re-read the plugin's instrument once our edits have landed instead.
      if (writesInFlight > 0) { refetchAfterWrites = true; return; }
      instrument = typeof json === 'string' ? JSON.parse(json) : json;
      layersEv.emit(instrument);
    });
    window.__JUCE__.backend.addEventListener('meters', (m) => meterEv.emit(m));
    window.__JUCE__.backend.addEventListener('recorderState', (st) => recStateEv.emit(st));
    window.__JUCE__.backend.addEventListener('recorderTake', (t) => recTakeEv.emit(t));
    window.__JUCE__.backend.addEventListener('preset', (p) => presetEv.emit(p));
  } else {
    const { MockRecorder } = await import('./mock-recorder.js');
    const { mockNote } = await import('./mock-live.js');
    const { DEFAULT_ROUTES } = await import('./modmatrix.js');
    mockRec = new MockRecorder();
    mockRec.on('state', (st) => recStateEv.emit(st));
    mockRec.on('take', (t) => recTakeEv.emit(t));
    // Fake meters + stats so the preview feels alive. Held keys get a playhead moving through a
    // pretend 4.8 s sample in every layer that covers the note and velocity, like real voices.
    let t = 0;
    setInterval(() => {
      t += 0.04;
      const now = performance.now();
      const playheads = [];
      for (const [note, { start, vel }] of mockHeld)
        for (const l of instrument?.layers || [])
          if (note >= l.lo && note <= l.hi && vel >= l.vlo && vel <= l.vhi) playheads.push([l.id, 0, Math.min(1, (now - start) / 4800)]);
      if (mockResample) resampled += 0.033;
      const newest = [...mockHeld.values()].pop(), first = newest && playheads.length ? playheads[playheads.length - 1][0] : null;
      const live = mockNote((id) => params.get(id).getValue(), instrument?.modRoutes ?? DEFAULT_ROUTES, first, newest ? (now - newest.start) / 1000 : 0);
      if (first === null) delete live.note;
      meterEv.emit({ memory: 212.4, gaps: 0, resampling: mockResample ? resampled : -1, l: 0.55 + 0.1 * Math.sin(t), r: 0.5 + 0.1 * Math.cos(t * 1.3), voices: 6, cpu: 4.1, playheads, keys: [...mockHeld.keys()], ...live });
    }, 33);
  }

  // ---------- preview-mode presets (localStorage), same results as Source/PresetManager ----------
  const mockPresets = {
    current: { name: 'Init', category: '', path: '' },
    group: '*all',
    keys(name) { try { return JSON.parse(localStorage.getItem('mtya.' + name) || '[]'); } catch { return []; } },
    storeKeys(name, list) { try { localStorage.setItem('mtya.' + name, JSON.stringify(list)); } catch { /* storage blocked */ } },
    used(path) { if (this.group !== '*used') this.storeKeys('used', [path, ...this.keys('used').filter((x) => x !== path)].slice(0, 24)); },
    moved(from, to) { for (const n of ['favourites', 'used']) this.storeKeys(n, this.keys(n).map((x) => (x === from ? to : x)).filter(Boolean)); },
    shown() {
      const all = this.list(), g = this.group;
      const some = all.filter((p) => g === '*all' || (g === '*favourites' ? p.favourite : g === '*used' ? p.used >= 0 : p.category === g));
      if (g === '*used') some.sort((a, b) => a.used - b.used);
      return some.length ? some : all;
    },
    all() { try { return JSON.parse(localStorage.getItem('mtya.presets') || '[]'); } catch { return []; } },
    store(list) { try { localStorage.setItem('mtya.presets', JSON.stringify(list)); } catch { /* storage blocked */ } },
    setCurrent(p) { this.current = { name: p.name, category: p.category, path: p.path }; presetEv.emit(this.current); },
    list() {
      const favourites = this.keys('favourites'), used = this.keys('used');
      return this.all().map(({ name, category, path }) => ({ name, category, path, favourite: favourites.includes(path), used: used.indexOf(path) }))
        .sort((a, b) => (a.category || '').localeCompare(b.category || '') || a.name.localeCompare(b.name));
    },
    async load(path) {
      const p = this.all().find((x) => x.path === path);
      if (!p) return { ok: false, message: 'Preset not found' };
      for (const [id, v] of params) v.setValue(id in p.params ? p.params[id] : v.spec.default);
      instrument = JSON.parse(JSON.stringify(p.instrument));
      layersEv.emit(instrument);
      this.used(path);
      this.setCurrent(p);
      return { ok: true, message: `Loaded “${p.name}”` };
    },
    save(name, category) {
      if (!name) return { ok: false, message: 'Give the preset a name' };
      const values = {};
      for (const [id, v] of params) values[id] = v.getValue();
      const path = (category ? category + '/' : '') + name;
      const list = this.all().filter((x) => x.path !== path);
      list.push({ name, category, path, params: values, instrument: JSON.parse(JSON.stringify(instrument)) });
      this.store(list);
      this.used(path);
      this.setCurrent({ name, category, path });
      return { ok: true, message: `Saved “${name}”` };
    },
    favourite(path) {
      const list = this.keys('favourites');
      this.storeKeys('favourites', list.includes(path) ? list.filter((x) => x !== path) : [...list, path]);
      return { ok: true };
    },
    rename(from, name, category) {
      const list = this.all(), p = list.find((x) => x.path === from), path = (category ? category + '/' : '') + name;
      if (!p) return { ok: false, message: 'Preset not found' };
      if (!name) return { ok: false, message: 'Give the preset a name' };
      if (path !== from && list.some((x) => x.path === path)) return { ok: false, message: `There is already a preset called “${name}” there` };
      Object.assign(p, { name, category, path });
      this.store(list);
      this.moved(from, path);
      if (this.current.path === from) this.setCurrent(p);
      return { ok: true, message: `Renamed to “${name}”` };
    },
    remove(path) {
      const p = this.all().find((x) => x.path === path);
      if (!p) return { ok: false, message: 'Preset not found' };
      this.store(this.all().filter((x) => x.path !== path));
      this.moved(path, '');
      if (this.current.path === path) this.setCurrent({ ...this.current, path: '' });
      return { ok: true, message: `“${p.name}” is in the bin` };
    },
    async random() {
      const list = this.shown(), others = list.filter((p) => p.path !== this.current.path), from = others.length ? others : list;
      if (!list.length) return { ok: false, message: 'No presets yet: press Save to make one' };
      return this.load(from[Math.floor(Math.random() * from.length)].path);
    },
    async step(d) {
      const list = this.shown();
      if (!list.length) return { ok: false, message: 'No presets yet: press Save to make one' };
      const i = list.findIndex((x) => x.path === this.current.path);
      const next = i < 0 ? (d > 0 ? 0 : list.length - 1) : (i + d + list.length) % list.length;
      return this.load(list[next].path);
    },
    async init(name = 'Init', instrumentJson = '') {
      // Same clean starting point as Source/PresetManager::init (ui/clean-init.json)
      const clean = await (await fetch('clean-init.json')).json();
      for (const [id, v] of params) v.setValue(id in clean.params ? clean.params[id] : v.spec.default);
      instrument = instrumentJson ? JSON.parse(instrumentJson) : JSON.parse(JSON.stringify(clean.instrument));
      layersEv.emit(instrument);
      this.setCurrent({ name, category: '', path: '' });
      return { ok: true, message: name === 'Init' ? 'Clean Init sound: no effects, no layers' : `New instrument “${name}”`, instrument: JSON.stringify(instrument) };
    }
  };
  // ---------- preview-mode sample tools: the same edits to the instrument, without looking at audio ----------
  const mockSettings = { mpe: false, mpeRange: 48, bendRange: 2, memoryMB: 1024, tuningName: 'Standard', followsMts: false, mtsConnected: false, scales: ['Just', 'Pythagorean'] };
  const mockCompare = { b: false, other: null };
  function mockSample(id, variation, edit) {
    const inst = JSON.parse(JSON.stringify(instrument)), l = inst.layers.find((x) => x.id === id);
    if (!l) return { ok: false, message: 'Select a layer first' };
    let s = l.samples[variation || 0];
    if (typeof s !== 'object') s = l.samples[variation || 0] = { file: s, start: 0, end: 1, loopStart: 0.3, loopEnd: 0.8 };
    const message = edit(s);
    instrument = inst;
    layersEv.emit(instrument);
    return { ok: true, message };
  }
  async function mockCommand(name, ...args) {
    switch (name) {
      case 'getSettings': return { ...mockSettings };
      case 'setSettings': Object.assign(mockSettings, JSON.parse(args[0])); return { ok: true };
      case 'tuning':
        if (args[0] === 'mts') mockSettings.followsMts = !!args[1]; else mockSettings.tuningName = args[0] === 'standard' ? 'Standard' : args[0];
        return { ok: true, message: args[0] === 'mts' ? '' : 'Tuning: ' + mockSettings.tuningName };
      case 'slice': return mockSample(args[0], args[1], (s) => {
        const n = args[2] === 'equal' ? args[3] : args[2] === 'transients' ? Math.round(4 + args[3] / 8) : 0, w = (i) => (args[2] === 'transients' && i ? 0.25 * Math.sin(i * 2.4) : 0);
        s.slices = Array.from({ length: n }, (_, i) => Math.round((s.start + (i + w(i)) * (s.end - s.start) / n) * 1e6) / 1e6);
        delete s.warp;
        return n ? `${n} slices` : '16 equal slices';
      });
      case 'findLoop': return mockSample(args[0], args[1], (s) => { s.loopStart = 0.412; s.loopEnd = 0.866; return 'Loop of 2.18 s, 98 % match'; });
      case 'tempo': return mockSample(args[0], args[1], (s) => {
        if (args[2] === 'set') s.bpm = args[3]; else if (args[2] === 'guess' || !s.bpm) s.bpm = 100;
        if (args[2] === 'warp') s.warp = [[0, 0], [1, 8]]; else delete s.warp;
        return s.bpm + ' BPM, 8.0 beats';
      });
      case 'resample': mockResample = !mockResample; resampled = 0; return { ok: true, message: mockResample ? 'Recording what you play. Press again to stop.' : 'Preview: nothing was recorded' };
      case 'presetList': return mockPresets.list();
      case 'presetCurrent': return mockPresets.current;
      case 'presetLoad': return mockPresets.load(args[0]);
      case 'presetSave': return mockPresets.save(String(args[0] || '').trim(), String(args[1] || '').trim());
      case 'presetFavourite': return mockPresets.favourite(args[0]);
      case 'presetRandom': return mockPresets.random();
      case 'presetRename': return mockPresets.rename(args[0], String(args[1] || '').trim(), String(args[2] || '').trim());
      case 'presetDelete': return mockPresets.remove(args[0]);
      case 'presetGroup': if (args[0] !== undefined) mockPresets.group = args[0]; return mockPresets.group;
      case 'presetPrev': return mockPresets.step(-1);
      case 'presetNext': return mockPresets.step(1);
      case 'presetInit': return mockPresets.init();
      case 'presetNew': return mockPresets.init(String(args[0] || '').trim() || 'New Instrument', args[1]);
      case 'presetShow': mockPresets.setCurrent({ name: args[0], category: args[1], path: args[2] }); return { ok: true };
      case 'compare': {
        const copy = () => JSON.stringify({ params: [...params].map(([id, p]) => [id, p.getValue()]), instrument, preset: mockPresets.current });
        if (args[0] === 'copy') { mockCompare.other = copy(); return { b: mockCompare.b, message: mockCompare.b ? 'Copied B to A' : 'Copied A to B' }; }
        if (args[0] === 'toggle') {
          const next = mockCompare.other;
          mockCompare.other = copy();
          mockCompare.b = !mockCompare.b;
          if (next) {
            const s = JSON.parse(next);
            s.params.forEach(([id, v]) => params.get(id).setValue(v));
            instrument = s.instrument;
            layersEv.emit(instrument);
            mockPresets.setCurrent(s.preset);
          }
        }
        return { b: mockCompare.b };
      }
      case 'peaks': return { ok: false, meta: 'Preview: no audio files' };
      case 'about': return { version: '0.2.0', format: 'Browser preview' };
      default: return { ok: false, reason: 'preview' };
    }
  }

  const api = {
    inPlugin,
    spec,
    param(id) {
      const p = scoped.get(id) || params.get(id);
      if (!p) throw new Error('Unknown parameter id: ' + id + ' (add it to params.json)');
      return p;
    },
    // The instrument's own knob, ignoring any layer's settings
    globalParam: (id) => params.get(id),
    // Which layer the per-layer engine settings belong to (a function returning the selected layer)
    setEngineScope(getLayer) { scopeLayer = getLayer; scoped.forEach((p) => p.refresh()); },
    // Re-read after the selection or a layer's "own" switch changed
    refreshEngineScope() { scoped.forEach((p) => p.refresh()); },
    loadInstrument,
    getInstrument: () => instrument,
    // Replace the whole instrument (layers + global settings). Cheap enough for a few hundred layers.
    setInstrument(next) { return (lastWrite = this.write(next)); },
    delayed,
    flushEdits,
    async write(next) {
      instrument = next;
      if (inPlugin) {
        writesInFlight++;
        try { await native('setInstrument')(JSON.stringify(next)); }
        finally { writesInFlight--; }
        if (writesInFlight === 0 && refetchAfterWrites) {
          refetchAfterWrites = false;
          const latest = JSON.parse(await native('getInstrument')());
          if (writesInFlight === 0) instrument = latest;
        }
      }
      layersEv.emit(instrument);
    },
    onInstrument: (fn) => layersEv.on(fn),
    onEdit: (fn) => editEv.on(fn),
    onMeters: (fn) => meterEv.on(fn),
    onPreset: (fn) => presetEv.on(fn),
    async noteOn(note, vel) { if (inPlugin) await native('noteOn')(note, vel); else mockHeld.set(note, { start: performance.now(), vel }); },
    async noteOff(note) { if (inPlugin) await native('noteOff')(note); else mockHeld.delete(note); },
    async wheel(kind, value) { if (inPlugin) await native('wheel')(kind, value); },
    // Sample-recording assistant (Create page). Commands: start(plan) pause resume retake skip next goto(i) stop monitor(bool)
    async recorder(cmd, arg) {
      if (inPlugin) return native('recorder')(cmd, arg === undefined ? '' : JSON.stringify(arg));
      return mockRec.send(cmd, arg);
    },
    onRecorderState: (fn) => recStateEv.on(fn),
    onRecorderTake: (fn) => recTakeEv.on(fn),
    // Things the C++ side does: presets, file dialogs, sample analysis, instrument edits.
    // Returns { ok, message? } (or data). In the preview, presets are mocked; the rest says 'preview'.
    async command(name, ...args) {
      if (['presetLoad', 'presetPrev', 'presetNext', 'presetRandom', 'presetInit', 'presetNew'].includes(name)) editEv.emit('*');
      if (!inPlugin) return mockCommand(name, ...args);
      return native('command')(name, ...args);
    },
    // Opens a link in the system browser (the plugin only allows the About links)
    async openUrl(url) {
      if (inPlugin) return native('command')('openUrl', url);
      window.open(url, '_blank', 'noopener');
    }
  };
  return api;
}
