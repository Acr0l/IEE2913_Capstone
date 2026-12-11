// Experimento (no es prueba automática): node test/experimentos/fc_detectores.js. Ver MCU/ANALISIS_METODOS.md §4.
// Mismos escenarios que tests/test_ecg_analysis.c, en el Pan-Tompkins del Nodo (holter_db.js QrsDetector).
const H = require(require('path').resolve(__dirname, '../../data/holter_db.js'));
const gauss = (t, m, s) => Math.exp(-0.5 * ((t - m) / s) ** 2);
const wave = (t, a) => a * (0.12 * gauss(t, -0.16, 0.025) - 0.12 * gauss(t, -0.025, 0.010) + gauss(t, 0, 0.011) - 0.18 * gauss(t, 0.03, 0.010) + 0.30 * gauss(t, 0.25, 0.045));
let seed = 5; const rnd = () => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff; };
const rg = () => Math.sqrt(-2 * Math.log(rnd() + 1e-12)) * Math.cos(2 * Math.PI * rnd());
function run(name, { bpm = 75, amp = 3000, sigma = 0, stepEvery = 0, stepAmp = 0, secs = 40 }) {
  const fs = 250, rr = 60 / bpm, det = new H.QrsDetector(fs), beats = [];
  for (let i = 0; i < secs * fs; i++) {
    const t = i / fs; let ph = t % rr; if (ph > rr - 0.5) ph -= rr;
    let x = 8192 + wave(ph, amp) + (ph + rr < 0.5 ? wave(ph + rr, amp) : 0) + sigma * rg();
    if (stepEvery > 0 && Math.floor(t / stepEvery) % 2 === 1) x += stepAmp;
    const r = det.push(Math.max(1, Math.min(15000, x)));
    if (r !== null) beats.push(r);
  }
  const rrs = []; for (let k = 1; k < beats.length; k++) rrs.push((beats[k] - beats[k - 1]) / fs);
  const last = rrs.slice(-5).sort((a, b) => a - b);
  const hr = last.length ? Math.round(60 / last[last.length >> 1]) : 0;
  console.log(`${name.padEnd(46)} latidos ${String(beats.length).padStart(3)}/${Math.floor(secs / rr)}  FC(mediana 5)=${hr}`);
}
run('limpio 75', {});
run('ruido sigma 300', { sigma: 300 });
run('saltos 4000 cada 4 s', { stepEvery: 4, stepAmp: 4000 });
run('saltos 4000 cada 1 s (movimiento continuo)', { stepEvery: 1, stepAmp: 4000 });
run('saltos 2000 cada 0,5 s', { stepEvery: 0.5, stepAmp: 2000 });
run('taquicardia 180', { bpm: 180 });
run('bradicardia 40', { bpm: 40 });

// Plantilla: cada latido detectado se compara (correlación) con el promedio de los latidos aceptados.
function runTpl(name, o) {
  const { bpm = 75, amp = 3000, sigma = 0, stepEvery = 0, stepAmp = 0, secs = 40 } = o;
  const fs = 250, rr = 60 / bpm, N = secs * fs, x = new Float64Array(N);
  for (let i = 0; i < N; i++) {
    const t = i / fs; let ph = t % rr; if (ph > rr - 0.5) ph -= rr;
    x[i] = 8192 + wave(ph, amp) + (ph + rr < 0.5 ? wave(ph + rr, amp) : 0) + sigma * rg() + (stepEvery > 0 && Math.floor(t / stepEvery) % 2 === 1 ? stepAmp : 0);
  }
  const det = new H.QrsDetector(fs), cand = [];
  for (let i = 0; i < N; i++) { const r = det.push(x[i]); if (r !== null) cand.push(r); }
  // señal de 5-15 Hz (causal simple: diferencia de medias móviles) para comparar formas, ventana ±60 ms
  const w = Math.round(0.06 * fs), seg = (c) => { const s = []; for (let k = c - w; k <= c + w; k++) s.push(x[Math.min(N - 1, Math.max(0, k))] - x[Math.min(N - 1, Math.max(0, k - 3))]); return s; };
  const corr = (a, b) => { const ma = a.reduce((s, v) => s + v, 0) / a.length, mb = b.reduce((s, v) => s + v, 0) / b.length; let n = 0, da = 0, db = 0; for (let i = 0; i < a.length; i++) { n += (a[i] - ma) * (b[i] - mb); da += (a[i] - ma) ** 2; db += (b[i] - mb) ** 2; } return n / Math.sqrt(da * db + 1e-9); };
  let tpl = null; const acc = [];
  for (const c of cand) {
    const s = seg(c);
    if (!tpl) { tpl = s; acc.push(c); continue; }
    if (corr(s, tpl) >= 0.8) { acc.push(c); tpl = tpl.map((v, i) => 0.9 * v + 0.1 * s[i]); }
  }
  const rrs = []; for (let k = 1; k < acc.length; k++) rrs.push((acc[k] - acc[k - 1]) / fs);
  const last = rrs.slice(-5).sort((a, b) => a - b);
  console.log(`  con plantilla: ${name.padEnd(36)} aceptados ${String(acc.length).padStart(3)}/${Math.floor(secs / rr)}  FC=${last.length ? Math.round(60 / last[last.length >> 1]) : 0}`);
}
console.log('');
runTpl('limpio 75', {});
runTpl('saltos 4000 cada 1 s', { stepEvery: 1, stepAmp: 4000 });
runTpl('saltos 2000 cada 0,5 s', { stepEvery: 0.5, stepAmp: 2000 });
runTpl('taquicardia 180', { bpm: 180 });
