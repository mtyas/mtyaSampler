// Undo and redo for everything on the page: knobs, layers, sample points, modulation, effects order, presets.
//
// A step holds only what changed: { params: { id: [before, after] }, inst: [before, after], preset: [before, after] }.
// Knob moves count when they come from the page (bridge.onEdit); host automation just moves the known values along.
// Edits that follow each other within a moment, or during one drag, are one step. The steps last while the window is open.

const IDLE_MS = 350, NATIVE_MS = 700, MAX_STEPS = 100, MAX_CHARS = 40e6;

export function createHistory(bridge, paramIds) {
  const known = {}, listeners = new Set();
  let knownInst = JSON.stringify(bridge.getInstrument()), knownPreset = null;
  let done = [], undone = [], pending = null, timer = 0, held = false, applying = false, quietUntil = 0, presetUntil = 0;

  const read = (id) => bridge.globalParam(id).getValue();
  paramIds.forEach((id) => { known[id] = read(id); });
  const same = (a, b) => a === b || (typeof a === 'number' && typeof b === 'number' && Math.abs(a - b) <= 1e-6 * Math.max(1, Math.abs(a)));
  const now = () => performance.now();
  const tell = () => listeners.forEach((fn) => fn());

  const open = () => {
    if (!pending) { pending = { params: {}, inst: null, preset: null }; tell(); }
    return pending;
  };
  const schedule = (ms = IDLE_MS) => { clearTimeout(timer); timer = setTimeout(commit, ms); };

  function commit() {
    clearTimeout(timer);
    if (!pending) return;
    if (held) { schedule(); return; }
    const step = { params: {}, inst: null, preset: null };
    for (const [id, before] of Object.entries(pending.params)) {
      const after = read(id);
      if (!same(before, after)) step.params[id] = [before, after];
      known[id] = after;
    }
    if (pending.inst !== null && pending.inst !== knownInst) step.inst = [pending.inst, knownInst];
    if (pending.preset && JSON.stringify(pending.preset) !== JSON.stringify(knownPreset)) step.preset = [pending.preset, knownPreset];
    pending = null;
    if (!Object.keys(step.params).length && !step.inst && !step.preset) { tell(); return; }
    done.push(step);
    undone = [];
    let chars = 0;
    for (let i = done.length - 1; i >= 0; i--) {
      chars += done[i].inst ? done[i].inst[0].length + done[i].inst[1].length : 0;
      if (done.length - i > MAX_STEPS || chars > MAX_CHARS) { done = done.slice(i + 1); break; }
    }
    tell();
  }

  async function apply(step, side) {
    applying = true;
    try {
      for (const [id, values] of Object.entries(step.params)) {
        const p = bridge.globalParam(id);
        p.begin(); p.setValue(values[side]); p.end();
        known[id] = values[side];
      }
      if (step.inst) {
        knownInst = step.inst[side];
        await bridge.setInstrument(JSON.parse(knownInst));
        knownInst = JSON.stringify(bridge.getInstrument());
        bridge.refreshEngineScope();
      }
      if (step.preset && step.preset[side]) {
        knownPreset = step.preset[side];
        presetUntil = now() + NATIVE_MS;
        await bridge.command('presetShow', knownPreset.name, knownPreset.category, knownPreset.path);
      }
    } finally { applying = false; }
  }

  // ---------- what happens on the page ----------
  bridge.onEdit((id) => {
    if (applying) return;
    const p = open();
    if (id === '*') {   // a preset: any control may change, from the plugin's side
      paramIds.forEach((x) => { if (!(x in p.params)) p.params[x] = known[x]; });
      if (knownPreset) p.preset ||= knownPreset;
      presetUntil = now() + NATIVE_MS;
      schedule(NATIVE_MS);
      return;
    }
    if (id && !(id in p.params)) p.params[id] = known[id];
    schedule();
  });
  paramIds.forEach((id) => bridge.globalParam(id).onChange((v) => { if (!pending || !(id in pending.params)) known[id] = v; }));
  bridge.onInstrument((inst) => {
    if (applying) return;
    const next = JSON.stringify(inst);
    if (next === knownInst) return;
    if (now() >= quietUntil) {
      const p = open();
      if (p.inst === null) p.inst = knownInst;
      schedule(now() < presetUntil ? NATIVE_MS : IDLE_MS);
    }
    knownInst = next;
  });
  bridge.onPreset((p) => {
    const expected = now() < presetUntil || !knownPreset;
    knownPreset = { name: p.name || '', category: p.category || '', path: p.path || '' };
    if (!expected && !applying && !pending) api.forget();   // the host opened a project
  });
  bridge.command('presetCurrent').then((p) => { if (!knownPreset && p && p.name !== undefined) knownPreset = { name: p.name, category: p.category || '', path: p.path || '' }; });

  window.addEventListener('pointerdown', () => { held = true; }, true);
  for (const e of ['pointerup', 'pointercancel', 'blur']) window.addEventListener(e, () => { held = false; }, true);

  const describe = (step) => {
    if (!step) return '';
    if (step.preset) return 'preset';
    const ids = Object.keys(step.params);
    if (step.inst) return ids.length ? 'several changes' : 'instrument';
    return ids.length === 1 ? bridge.globalParam(ids[0]).spec.name || ids[0] : ids.length + ' controls';
  };

  const api = {
    canUndo: () => done.length > 0 || pending !== null,
    canRedo: () => undone.length > 0,
    undoName: () => describe(done[done.length - 1]),
    redoName: () => describe(undone[undone.length - 1]),
    onChange: (fn) => { listeners.add(fn); },
    async undo() {
      held = false;
      await bridge.flushEdits();
      commit();
      const step = applying ? null : done.pop();
      if (!step) { tell(); return false; }
      undone.push(step);
      await apply(step, 0);
      tell();
      return true;
    },
    async redo() {
      held = false;
      await bridge.flushEdits();
      commit();
      const step = applying ? null : undone.pop();
      if (!step) { tell(); return false; }
      done.push(step);
      await apply(step, 1);
      tell();
      return true;
    },
    // Another sound altogether (A/B, a project the host opened): what comes in next is the new starting point
    forget() {
      clearTimeout(timer);
      done = []; undone = []; pending = null;
      quietUntil = now() + NATIVE_MS;
      presetUntil = quietUntil;
      tell();
    }
  };
  return api;
}

export function setupHistory(bridge, ui, paramIds) {
  const history = createHistory(bridge, paramIds);
  const $ = (id) => document.getElementById(id);
  const undo = $('undo-btn'), redo = $('redo-btn'), ab = $('ab-btn');
  const show = () => {
    undo.disabled = !history.canUndo();
    redo.disabled = !history.canRedo();
    undo.title = history.canUndo() ? `Undo ${history.undoName()}  (Ctrl/Cmd+Z)`.replace('  ', ' ') : 'Nothing to undo';
    redo.title = history.canRedo() ? `Redo ${history.redoName()}  (Shift+Ctrl/Cmd+Z)` : 'Nothing to redo';
  };
  undo.onclick = () => history.undo();
  redo.onclick = () => history.redo();
  history.onChange(show);
  show();

  window.addEventListener('keydown', (e) => {
    if (!(e.metaKey || e.ctrlKey) || e.altKey || e.target.closest('input,textarea')) return;
    const k = e.key.toLowerCase();
    if (k !== 'z' && k !== 'y') return;
    e.preventDefault();
    if (k === 'y' || e.shiftKey) history.redo(); else history.undo();
  });

  // ---------- A/B ----------
  const showSide = (r) => { if (r && r.b !== undefined) ab.dataset.side = r.b ? 'b' : 'a'; };
  bridge.command('compare', 'state').then(showSide);
  ab.onclick = async () => {
    await bridge.flushEdits();
    history.forget();
    showSide(await bridge.command('compare', 'toggle'));
    history.forget();
  };
  ab.oncontextmenu = async (e) => {
    e.preventDefault();
    await bridge.flushEdits();
    const r = await bridge.command('compare', 'copy');
    showSide(r);
    if (r && r.message) ui.toast(r.message);
  };
  return history;
}
