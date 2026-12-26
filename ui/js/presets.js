// Preset header (name, previous/next), the preset browser and the Save dialog.
// Presets live in Documents/mtyaSampler/Presets/<Category>/<Name>.mtyapreset (Source/PresetManager.*).
// In the browser preview they're kept in localStorage by bridge.js.

import { modal, h } from './overlay.js';

export function setupPresets(bridge, ui) {
  const nameEl = document.getElementById('preset-name');
  const subEl = document.getElementById('preset-sub');
  let current = { name: 'Init', category: '', path: '' };

  const show = (p) => {
    current = { ...current, ...p };
    nameEl.textContent = current.name || 'Untitled';
    subEl.textContent = current.category || (current.path ? 'User' : 'Default sound');
  };
  bridge.onPreset(show);
  bridge.command('presetCurrent').then((p) => { if (p && p.name !== undefined) show(p); });

  const run = async (name, ...args) => {
    const r = await bridge.command(name, ...args);
    if (r && r.message) ui.toast(r.message);
    return r;
  };

  // ---------- browser ----------
  // Groups first (all, favourites, last used), then the categories. The header's arrows stay in the chosen one.
  const groups = [['*all', 'All'], ['*favourites', 'Favourites'], ['*used', 'Last used']];
  const inGroup = (g) => (p) => g === '*all' || (g === '*favourites' ? p.favourite : g === '*used' ? p.used >= 0 : (p.category || '') === g);

  async function browse() {
    let list = (await bridge.command('presetList')) || [];
    let group = (await bridge.command('presetGroup')) || '*all', query = '', editing = null;
    modal('Presets', (body, api) => {
      const side = h('div', { class: 'pb-cats', role: 'listbox', 'aria-label': 'Groups and categories' });
      const search = h('input', { type: 'search', placeholder: 'Search presets', 'aria-label': 'Search presets', spellcheck: 'false' });
      const items = h('div', { class: 'pb-list', role: 'listbox', 'aria-label': 'Presets' });

      const choose = (g) => { group = g; bridge.command('presetGroup', g); renderCats(); renderItems(); };
      const refresh = async () => {
        list = (await bridge.command('presetList')) || [];
        if (!group.startsWith('*') && !list.some(inGroup(group))) choose('*all');
        else { renderCats(); renderItems(); }
      };
      const renderCats = () => {
        side.innerHTML = '';
        const cats = [...new Set(list.map((p) => p.category || ''))].map((c) => [c, c || 'User']);
        [...groups, ...cats].forEach(([id, label], i) => {
          const b = h('button', { 'aria-selected': String(id === group), role: 'option', class: i === groups.length ? 'first-cat' : '' },
            h('span', {}, label), h('span', { class: 'meta' }, String(list.filter(inGroup(id)).length)));
          b.onclick = () => choose(id);
          side.append(b);
        });
      };
      const load = async (p) => {
        const r = await run('presetLoad', p.path);
        if (r && r.ok) await refresh();
      };
      // The name and category of one preset, edited in its row
      const editRow = (p) => {
        const name = h('input', { type: 'text', spellcheck: 'false', 'aria-label': 'Preset name' });
        const cat = h('input', { type: 'text', spellcheck: 'false', 'aria-label': 'Category', placeholder: 'Category' });
        name.value = p.name; cat.value = p.category || '';
        const done = async (save) => {
          if (save) { const r = await run('presetRename', p.path, name.value.trim(), cat.value.trim()); if (!r || !r.ok) return; }
          editing = null;
          await refresh();
        };
        [name, cat].forEach((x) => { x.onkeydown = (e) => { if (e.key === 'Enter') done(true); }; });
        setTimeout(() => name.select(), 0);
        return h('div', { class: 'pb-item pb-edit' }, name, cat,
          h('button', { class: 'btn', onclick: () => done(false) }, 'Cancel'), h('button', { class: 'btn primary', onclick: () => done(true) }, 'Rename'));
      };
      const renderItems = () => {
        const top = items.scrollTop;
        items.innerHTML = '';
        const q = query.toLowerCase();
        const shown = list.filter(inGroup(group)).filter((p) => !q || p.name.toLowerCase().includes(q) || (p.category || '').toLowerCase().includes(q));
        if (group === '*used') shown.sort((a, b) => a.used - b.used);
        const nothing = !list.length ? 'No presets yet. Shape a sound, then press Save.' : q ? 'Nothing matches.' : group === '*favourites' ? 'Click a star to keep a preset here.' : 'Nothing here yet.';
        if (!shown.length) items.append(h('p', { class: 'meta pop-empty' }, nothing));
        shown.forEach((p) => {
          if (editing === p.path) { items.append(editRow(p)); return; }
          const star = h('button', { class: 'pb-star', 'aria-pressed': String(!!p.favourite), 'aria-label': `Favourite: ${p.name}`, title: 'Favourite' }, p.favourite ? '★' : '☆');
          star.onclick = async () => { await run('presetFavourite', p.path); await refresh(); };
          const b = h('button', { class: 'pb-name', role: 'option', 'aria-selected': String(p.path === current.path) },
            h('b', {}, p.name), h('span', { class: 'meta' }, p.category || 'User'));
          b.onclick = () => { if (p.path !== current.path) load(p); };
          const tools = h('span', { class: 'pb-tools' },
            h('button', { class: 'btn', 'aria-label': `Rename ${p.name}`, onclick: () => { editing = p.path; renderItems(); } }, 'Rename'),
            h('button', { class: 'btn', 'aria-label': `Delete ${p.name}`, onclick: async () => { await run('presetDelete', p.path); await refresh(); } }, 'Delete'));
          items.append(h('div', { class: 'pb-item', 'data-on': String(p.path === current.path), ondblclick: (e) => { if (e.target.closest('.pb-name')) api.close(); } }, star, b, tools));
        });
        items.scrollTop = top;
      };
      // The arrow keys walk through the list, and load as they go
      items.onkeydown = (e) => {
        const d = { ArrowDown: 1, ArrowUp: -1 }[e.key], names = [...items.querySelectorAll('.pb-name')], i = names.indexOf(e.target);
        if (!d || i < 0) return;
        e.preventDefault();
        const next = names[i + d];
        if (!next) return;
        const label = next.textContent;
        next.click();
        setTimeout(() => ([...items.querySelectorAll('.pb-name')].find((x) => x.textContent === label) || next).focus(), 60);
      };
      search.oninput = () => { query = search.value; renderItems(); };
      renderCats();
      renderItems();
      body.append(
        h('div', { class: 'pb' }, side, h('div', { class: 'pb-main' }, h('div', { class: 'pb-top' }, search,
          h('button', { class: 'btn', title: 'Loads any preset of this group', onclick: async () => { const r = await run('presetRandom'); if (r && r.ok) await refresh(); } }, 'Random')), items)),
        h('div', { class: 'pop-foot' },
          h('button', { class: 'btn', onclick: async () => { await run('presetInit'); api.close(); } }, 'Init sound'),
          bridge.inPlugin ? h('button', { class: 'btn', onclick: () => bridge.command('presetReveal') }, 'Show folder') : null,
          h('span', { class: 'meta' }, 'Click to load · double-click to load and close'),
          h('button', { class: 'btn primary', onclick: () => api.close() }, 'Done')));
    }, { width: 780 });
  }

  // ---------- save ----------
  async function save() {
    const list = (await bridge.command('presetList')) || [];
    modal('Save preset', (body, api) => {
      const name = h('input', { type: 'text', spellcheck: 'false', 'aria-label': 'Preset name' });
      const cat = h('input', { type: 'text', spellcheck: 'false', 'aria-label': 'Category', list: 'preset-cats' });
      const cats = h('datalist', { id: 'preset-cats' }, [...new Set(list.map((p) => p.category).filter(Boolean))].map((c) => h('option', { value: c })));
      name.value = current.name && current.name !== 'Init' ? current.name : '';
      cat.value = current.category || '';
      const warn = h('span', { class: 'meta warn' });
      const check = () => {
        const exists = list.some((p) => p.name.toLowerCase() === name.value.trim().toLowerCase() && (p.category || '') === cat.value.trim());
        warn.textContent = exists ? 'Replaces the existing preset' : '';
      };
      name.oninput = check; cat.oninput = check; check();
      const doSave = async () => {
        if (!name.value.trim()) { name.focus(); return; }
        const r = await run('presetSave', name.value.trim(), cat.value.trim());
        if (r && r.ok) api.close();
      };
      name.onkeydown = (e) => { if (e.key === 'Enter') doSave(); };
      cat.onkeydown = (e) => { if (e.key === 'Enter') doSave(); };
      body.append(
        h('div', { class: 'fields c2' },
          h('div', { class: 'field' }, h('label', {}, 'Name'), name),
          h('div', { class: 'field' }, h('label', {}, 'Category'), cat, cats)),
        h('div', { class: 'pop-foot' }, warn, h('span', { style: 'flex:1' }),
          h('button', { class: 'btn', onclick: () => api.close() }, 'Cancel'),
          h('button', { class: 'btn primary', onclick: doSave }, 'Save')));
    }, { width: 480 });
  }

  return {
    actions: {
      presetBrowse: browse,
      presetSave: save,
      presetPrev: () => run('presetPrev'),
      presetNext: () => run('presetNext')
    }
  };
}
