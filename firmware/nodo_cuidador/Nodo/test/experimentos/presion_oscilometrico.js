// Experimento (no es prueba automática): node test/experimentos/presion_oscilometrico.js. Ver MCU/ANALISIS_METODOS.md §4.
// Experimento: error NUMÉRICO del método oscilométrico (razones fijas 0,70/0,65) a 3 mmHg/s, sin error de razón:
// la "verdad" es el cruce exacto de las razones sobre la envolvente gaussiana conocida.
const H = require(require('path').resolve(__dirname, '../../data/holter_db.js'));
const MAP = 93, W_HI = 32, W_LO = 26, RS = 0.70, RD = 0.65;
const truth = { map: MAP, sbp: MAP + W_HI * Math.sqrt(-Math.log(RS)), dbp: MAP - W_LO * Math.sqrt(-Math.log(RD)) };
let seed = 1; const rnd = () => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff; };
const gauss = () => Math.sqrt(-2 * Math.log(rnd() + 1e-12)) * Math.cos(2 * Math.PI * rnd());
function synth(hr, shape, artifact) {
  const fs = 50, ac = [], p = [], beats = [];
  let P = 180, t = 0, beatT = 0, period = 60 / hr;
  while (P > 38) {
    P -= 3 / fs; t += 1 / fs; beatT += 1 / fs;
    if (beatT >= period) { beatT -= period; period = (60 / hr) * (1 + 0.04 * gauss()); beats.push(ac.length); }
    const w = P > MAP ? W_HI : W_LO, A = 400 * Math.exp(-(((P - MAP) / w) ** 2));
    const ph = beatT / period;
    const wave = shape === 'sine' ? Math.sin(2 * Math.PI * ph)
      : (Math.exp(-(((beatT - 0.12) / 0.05) ** 2)) + 0.35 * Math.exp(-(((beatT - 0.38) / 0.09) ** 2)) - 0.35) * 1.6;
    let a = 5898 + A * wave + 3 * gauss();
    if (artifact && Math.abs(P - 140) < 1.2) a += 900 * Math.sin(2 * Math.PI * 1.5 * t);   // movimiento de ~1 s
    ac.push(a); p.push(P + 0.17 * gauss() + 0.6 * A / 400 * wave);   // la presión de manga también "late"
  }
  return { ac, p, beats };
}
// D: una amplitud por latido (máx - mín de la AC filtrada en fase cero dentro de cada latido). Con ECG, el latido es
// [R, R siguiente) (aquí: los inicios reales; el pulso llega ~0,1-0,25 s después de la R, igual cae dentro).
// E: sin ECG: los latidos se delimitan por los máximos sistólicos (máximo local con separación >= 0,33 s).
function perBeat(ac, p, fs, beats, interp) {
  const a = filtfilt1(bpLike(fs), ac), pp = filtfilt1(() => rcLP(0.3, fs), p);
  let b = beats;
  if (!b) {   // E: máximos locales dominantes
    b = []; const half = Math.round(0.33 * fs);
    for (let i = half; i < a.length - half; i++) {
      let isMax = true; for (let j = i - half; j <= i + half; j++) if (a[j] > a[i]) { isMax = false; break; }
      if (isMax) b.push(Math.max(0, i - Math.round(0.15 * fs)));
    }
  }
  const env = [];
  for (let k = 0; k + 1 < b.length; k++) {
    let mx = -Infinity, mn = Infinity; for (let i = b[k]; i < b[k + 1]; i++) { if (a[i] > mx) mx = a[i]; if (a[i] < mn) mn = a[i]; }
    const amp = mx - mn; if (amp >= 8) env.push({ amp, p: pp[Math.round((b[k] + b[k + 1]) / 2)] });
  }
  // rechazo simple de artefactos: un latido con amplitud > 1,6 x la mediana de sus 4 vecinos no cuenta
  const ok = env.filter((e, i) => { const nb = env.slice(Math.max(0, i - 2), i).concat(env.slice(i + 1, i + 3)).map((x) => x.amp).sort((x, y) => x - y); if (nb.length < 2) return true; const med = nb[nb.length >> 1]; return e.amp <= 1.6 * med; });
  return pick(ok, interp);
}
function pick(env, interp) {
  if (env.length < 16) return null;
  let mi = 0; env.forEach((e, i) => { if (e.amp > env[mi].amp) mi = i; });
  if (mi < 3 || env.length - 1 - mi < 3) return null;
  const am = env[mi].amp; let si = -1, di = -1;
  for (let i = 0; i < mi; i++) if (env[i].amp / am >= RS) { si = i; break; }
  for (let i = mi + 1; i < env.length; i++) if (env[i].amp / am <= RD) { di = i; break; }
  if (si <= 0 || di < 0) return null;
  const lerp = (e0, e1, r) => e0.p + (e1.p - e0.p) * ((r * am - e0.amp) / (e1.amp - e0.amp));
  const r = interp ? { map: env[mi].p, sbp: lerp(env[si - 1], env[si], RS), dbp: lerp(env[di - 1], env[di], RD) } : { map: env[mi].p, sbp: env[si].p, dbp: env[di].p };
  if (!(r.dbp < r.map && r.map < r.sbp) || r.sbp - r.dbp < 15) return null;
  return r;
}
// --- variante B/C: mismo método, filtros de fase cero a posteriori ---
function filtfilt1(make, xs) { const f = make(); const y = xs.map((v) => f(v)); const g = make(); return y.reverse().map((v) => g(v)).reverse(); }
function bpLike(fs) { return () => { const b = iirBandpassLocal(0.5, 5, fs); return b; }; }
function iirBandpassLocal(low, high, fs) { // copia del de holter_db.js
  const dt = 1 / fs, rcH = 1 / (2 * Math.PI * low), aH = rcH / (rcH + dt), rcL = 1 / (2 * Math.PI * high), aL = dt / (rcL + dt);
  let xp = null, yp = 0, lp = null;
  return (xv) => { if (xp === null) { xp = xv; yp = 0; } const h = aH * (yp + xv - xp); xp = xv; yp = h; if (lp === null) { lp = h; return h; } lp = aL * h + (1 - aL) * lp; return lp; };
}
function rcLP(fc, fs) { const dt = 1 / fs, rc = 1 / (2 * Math.PI * fc), a = dt / (rc + dt); let y = null; return (x) => (y = (y === null ? x : y + a * (x - y))); }
function oscZero(ac, p, fs, interp) {
  const a = filtfilt1(bpLike(fs), ac), pp = filtfilt1(() => rcLP(0.3, fs), p);
  const env = []; let last = null, lastSign = 0, prev = null; const minSep = 10;
  for (let i = 0; i < a.length; i++) {
    if (last !== null) {
      const s = a[i] - last, sign = s > 0 ? 1 : (s < 0 ? -1 : 0);
      if (sign && lastSign && sign !== lastSign) {
        const type = lastSign > 0 ? 1 : -1, val = last, n = i - 1;
        if (!prev) prev = { type, val, n };
        else if (type === prev.type) { if ((type > 0 && val > prev.val) || (type < 0 && val < prev.val)) prev = { type, val, n }; }
        else if (n - prev.n >= minSep) { const amp = Math.abs(val - prev.val); if (amp >= 8) env.push({ amp, p: pp[Math.round((n + prev.n) / 2)] }); prev = { type, val, n }; }
      }
      if (sign) lastSign = sign;
    }
    last = a[i];
  }
  let mi = 0; env.forEach((e, i) => { if (e.amp > env[mi].amp) mi = i; });
  const am = env[mi].amp;
  let si = -1, di = -1;
  for (let i = 0; i < mi; i++) if (env[i].amp / am >= RS) { si = i; break; }
  for (let i = mi + 1; i < env.length; i++) if (env[i].amp / am <= RD) { di = i; break; }
  if (si <= 0 || di < 0) return null;
  if (!interp) return { map: env[mi].p, sbp: env[si].p, dbp: env[di].p };
  const lerp = (e0, e1, r) => e0.p + (e1.p - e0.p) * ((r * am - e0.amp) / (e1.amp - e0.amp));
  let map = env[mi].p;
  if (mi > 0 && mi < env.length - 1) {   // parábola por los 3 puntos del máximo
    const [x0, x1, x2] = [env[mi - 1].p, env[mi].p, env[mi + 1].p], [y0, y1, y2] = [env[mi - 1].amp, env[mi].amp, env[mi + 1].amp];
    const den = (x0 - x1) * (x0 - x2) * (x1 - x2);
    const A = (x2 * (y1 - y0) + x1 * (y0 - y2) + x0 * (y2 - y1)) / den, B = (x2 * x2 * (y0 - y1) + x1 * x1 * (y2 - y0) + x0 * x0 * (y1 - y2)) / den;
    if (A < 0) { const v = -B / (2 * A); if (v <= Math.max(x0, x2) && v >= Math.min(x0, x2)) map = v; }
  }
  return { map, sbp: lerp(env[si - 1], env[si], RS), dbp: lerp(env[di - 1], env[di], RD) };
}
const stats = (a) => { const m = a.reduce((s, v) => s + v, 0) / a.length; return [m, Math.sqrt(a.reduce((s, v) => s + (v - m) ** 2, 0) / a.length)]; };
for (const shape of ['sine', 'pulso']) for (const art of [false, true]) {
  console.log(`\n== forma ${shape}${art ? ', con un artefacto de movimiento a 140 mmHg' : ''} (20 semillas por FC; error = estimado - verdad; media ± DE) ==`);
  console.log('FC   | A actual: PAS PAM PAD          | D por latido con ECG + interp  | E por latido sin ECG + interp');
  for (const hr of [50, 70, 90, 110]) {
    const E = { A: { sbp: [], map: [], dbp: [] }, D: { sbp: [], map: [], dbp: [] }, E: { sbp: [], map: [], dbp: [] } };
    let fails = { A: 0, D: 0, E: 0 };
    for (let s = 0; s < 20; s++) {
      seed = 1000 * hr + s + (art ? 7 : 0) + (shape === 'sine' ? 0 : 3);
      const d = synth(hr, shape, art);
      const a = H.oscillometric(d.ac, d.p, 50);
      const r = { A: a.status === 'ok' ? a : null, D: perBeat(d.ac, d.p, 50, d.beats, true), E: perBeat(d.ac, d.p, 50, null, true) };
      for (const k of ['A', 'D', 'E']) { if (!r[k]) { fails[k]++; continue; } for (const q of ['sbp', 'map', 'dbp']) E[k][q].push(r[k][q] - truth[q]); }
    }
    const f = (k) => ['sbp', 'map', 'dbp'].map((q) => E[k][q].length ? stats(E[k][q]).map((v) => v.toFixed(1)).join('±') : '--').join('  ') + (fails[k] ? ` (${fails[k]} inv.)` : '');
    console.log(`${String(hr).padStart(3)}  | ${f('A').padEnd(30)} | ${f('D').padEnd(30)} | ${f('E')}`);
  }
}
