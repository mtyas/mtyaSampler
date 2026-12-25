// Browser preview: what a held note would be doing, in the shape of the plugin's "note" (meters).
// Only the parts the page draws, worked out from the knobs and the instrument's routes; the plugin
// sends the real thing (SamplerEngine::getLiveNote).

import { reachMaths } from './modmatrix.js';

export function mockNote(val, routes, layerId, seconds) {
  const env = [1, 2, 3].map((n) => {
    const [a, d, s] = ['attack', 'decay', 'sustain'].map((k) => val(`env${n}_${k}`));
    return seconds < a ? seconds / a : Math.max(s / 100, 1 - (seconds - a) / d);
  });
  const cycles = [1, 2, 3, 4].map((n) => val(`lfo${n}_phase`) / 360 + seconds * val(`lfo${n}_rate`));
  const lfo = cycles.map((c, i) => {
    const n = i + 1, u = c % 1, fade = val(`lfo${n}_fade`) / 1000;
    const shape = [Math.sin(u * 2 * Math.PI), u < 0.25 ? u * 4 : u < 0.75 ? 2 - u * 4 : u * 4 - 4, 1 - 2 * u, u < 0.5 ? 1 : -1,
      [0.6, -0.3, 0.9, -0.8, 0.2, -0.5, 0.75, -0.1][Math.floor(c) % 8]][val(`lfo${n}_shape`)];
    return shape * val(`lfo${n}_depth`) / 100 * (fade > 0 ? Math.min(1, seconds / fade) : 1);
  });
  const source = (s) => {
    const m = /^c?(env|lfo|macro)(\d)$/.exec(s);
    return !m ? 0 : m[1] === 'env' ? env[m[2] - 1] : m[1] === 'lfo' ? lfo[m[2] - 1] : val(s) / 100;
  };
  const knobs = {};
  for (const [id, { target, apply }] of Object.entries(reachMaths)) {
    if (id.startsWith('region_')) continue;
    let sum = 0;
    for (const r of routes) if (r.target === target) sum += source(r.source) * r.amount / 100;
    knobs[id] = apply(val(id), sum);
  }
  knobs.flt_cutoff *= Math.pow(2, env[1] * val('flt_envamt') / 100 * 6);
  const offsets = {};
  for (const r of routes) if (r.target.startsWith('param:')) offsets[r.target.slice(6)] = (offsets[r.target.slice(6)] || 0) + source(r.source) * r.amount / 100;
  return { note: { layer: layerId, down: true, seconds, env, lfo, cycles, knobs }, offsets };
}
