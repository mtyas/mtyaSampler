// Getting sounds in: the Import button in the top bar, what an empty sound shows instead of a waveform,
// and files or folders dropped anywhere on the window.
import { popover, h } from './overlay.js';
import { fileOf } from './layers.js';

const AUDIO = /\.(wav|wave|bwf|aiff?|flac|ogg|mp3)$/i;
const ONE_FILE = /\.(sf2|mtyakit|dslibrary)$/i;      // instruments that hold their samples
const WITH_SAMPLES = /\.(sfz|dspreset)$/i;           // these need the samples next to them
const isBare = (l) => !!l && (!l.samples.length || fileOf(l.samples[0]) === '(drop a sample)');   // a layer from "Empty layer"
const TOO_BIG = 200 * 1024 * 1024;

export function setupImport(bridge, ui, { layers, tools, record }) {
  const $ = (id) => document.getElementById(id);

  const choices = [
    ['Samples…', 'One or more audio files. Note names in the file names (C3, F#2) set the keys', () => ui.command('importSampleFiles')],
    ['Folder of samples…', 'Every audio file in a folder and the folders in it', () => ui.command('importSamples')],
    ['Instrument or kit…', 'SFZ, DecentSampler, SoundFont 2 or mtyaSampler kit. Replaces the sound', () => tools.importInstrument()]
  ];
  const button = $('import-btn');
  button.onclick = () => popover(button, 'Import', (body, api) => {
    body.append(
      h('div', { class: 'import-menu' }, choices.map(([name, about, run]) =>
        h('button', { class: 'choice', onclick: () => { api.close(); run(); } }, h('b', {}, name), h('span', { class: 'meta' }, about)))),
      h('p', { class: 'meta pop-empty' }, 'You can also drop files or folders anywhere on the window.'));
  }, { width: 330 });

  // ---------- nothing to show yet ----------
  const btn = (text, run, main) => h('button', { class: main ? 'btn primary' : 'btn', onclick: run }, text);
  function renderEmpty() {
    const none = bridge.getInstrument().layers.length === 0, l = layers.current();
    for (const id of ['wave-empty', 'map-empty']) {
      const box = $(id);
      const silent = !none && id === 'wave-empty' && isBare(l);
      box.hidden = !(none || silent);
      box.innerHTML = '';
      if (none)
        box.append(h('b', {}, 'Drop samples or folders here'),
          h('span', { class: 'meta' }, 'WAV, AIFF, FLAC, OGG or MP3. They are mapped over the keys by their names.'),
          h('div', { class: 'row' }, btn('Choose samples…', choices[0][2], true), btn('Choose a folder…', choices[1][2]), btn('Open an instrument…', choices[2][2]), btn('Record', record)));
      else if (silent)
        box.append(h('b', {}, 'This layer has no sample yet'), h('div', { class: 'row' }, btn('Choose its sample…', () => ui.command('importSampleFiles', l.id), true)));
    }
    $('wave').classList.toggle('is-empty', !$('wave-empty').hidden);
    $('ruler').style.visibility = $('wave-empty').hidden ? '' : 'hidden';
  }

  // ---------- dropping ----------
  const zone = $('drop-zone');
  let depth = 0;
  const hasFiles = (e) => [...(e.dataTransfer?.types || [])].includes('Files');
  window.addEventListener('dragenter', (e) => { if (!hasFiles(e)) return; e.preventDefault(); depth++; zone.hidden = false; });
  window.addEventListener('dragover', (e) => { if (hasFiles(e)) { e.preventDefault(); e.dataTransfer.dropEffect = 'copy'; } });
  window.addEventListener('dragleave', () => { if (--depth <= 0) { depth = 0; zone.hidden = true; } });

  const readAll = (reader) => new Promise((ok, fail) => reader.readEntries(ok, fail));
  async function walk(entry, into) {
    if (entry.isFile) into.push(await new Promise((ok, fail) => entry.file(ok, fail)));
    else if (entry.isDirectory) {
      const reader = entry.createReader();
      for (let part = await readAll(reader); part.length; part = await readAll(reader))
        for (const e of part) await walk(e, into);
    }
  }
  const read = (f) => new Promise((ok, fail) => {
    const r = new FileReader();
    r.onload = () => ok(String(r.result).split(',')[1] || '');
    r.onerror = () => fail(r.error);
    r.readAsDataURL(f);
  });
  async function save(f) {      // one at a time, so that a big folder does not fill the memory
    const r = await bridge.command('saveDropped', f.name, await read(f));
    if (!r || !r.ok) throw new Error(r?.message || 'not saved');
    return r.path;
  }

  window.addEventListener('drop', async (e) => {
    if (!hasFiles(e)) return;
    e.preventDefault();
    depth = 0; zone.hidden = true;
    // Both must be read before the first wait: the browser empties them after the event
    const loose = [...e.dataTransfer.files];
    const entries = [...(e.dataTransfer.items || [])].map((i) => (i.webkitGetAsEntry ? i.webkitGetAsEntry() : null)).filter(Boolean);
    let files = loose;
    try {
      if (entries.some((x) => x.isDirectory)) { files = []; for (const x of entries) await walk(x, files); }
    } catch (err) { files = loose; console.error(err); }

    const instrument = files.find((f) => ONE_FILE.test(f.name));
    const audio = files.filter((f) => AUDIO.test(f.name)).sort((a, b) => a.name.localeCompare(b.name, undefined, { numeric: true }));
    if (!instrument && files.some((f) => WITH_SAMPLES.test(f.name))) { ui.toast('Open this one with Import > Instrument or kit, so that its samples are found'); return; }
    if (!instrument && !audio.length) { ui.toast('Drop WAV, AIFF, FLAC, OGG or MP3 files, or a folder of them'); return; }
    if (!bridge.inPlugin) { ui.toast('Dropping samples works inside the plugin'); return; }
    const big = (instrument ? [instrument] : audio).find((f) => f.size > TOO_BIG);
    if (big) { ui.toast(`“${big.name}” is over 200 MB: use the Import button for it`); return; }
    try {
      if (instrument) {
        ui.toast(`Opening ${instrument.name}…`);
        tools.importInstrument(await save(instrument));
        return;
      }
      const paths = [];
      for (const f of audio) {
        ui.toast(`Importing ${paths.length + 1} of ${audio.length}…`);
        paths.push(await save(f));
      }
      const l = layers.current();
      await ui.command('importDropped', JSON.stringify(paths), isBare(l) ? l.id : undefined);
    } catch (err) {
      ui.toast('Couldn’t read the dropped files. Try the Import button');
      console.error(err);
    }
  });

  return { renderEmpty };
}
