// ============================================================
//  Registro de la sesión (sección bajo el monitor en vivo).
//
//  Muestra lo que ya está copiado a este navegador (IndexedDB, ver holter_db.js),
//  sin esperar a que termine el monitoreo:
//   - Presión completa: la curva de manga de TODOS los ciclos, uno tras otro, con
//     el tiempo entre ciclos comprimido (un separador "+29 min"), así se recorren
//     cómodamente aunque estén separados por media hora. Arriba, una franja en
//     tiempo real ubica cada ciclo en la sesión. Por ciclo: resultado del Holter y
//     estimación local (mismo método), oscilaciones opcionales.
//   - ECG completo: navegador de toda la sesión (FC, cobertura, ciclos y alarmas)
//     con una ventana arrastrable, y el trazo en papel de 25 mm/s (la ventana es el
//     zoom, de 5 s a 5 min), filtrado de fase cero (por defecto 0,5–40 Hz + notch
//     de 50 Hz), con los latidos detectados.
//   - Eventos: alarmas, confirmaciones, mediciones, fallas, batería, SD.
//  El procesamiento del ECG (filtro y detector) es el mismo de holter_db.js: no
//  se cambia aquí. El ECG y la presión del monitor en vivo siguen siendo SOLO en vivo.
// ============================================================
(function () {
'use strict';
const H = window.HolterDB;
const $ = (id) => document.getElementById(id);
const root = $('registro');
if (!H || !root) return;

const COL = {};
// Los colores salen de las variables CSS del tema vigente (día/noche); se releen al cambiar de tema.
function loadColors() {
    const v = (n, fb) => (window.holterCssVar ? window.holterCssVar(n, fb) : fb);
    Object.assign(COL, {
        ecg: v('--ecg', '#3ee87f'), nibp: v('--nibp', '#4fc8f5'), nibp2: v('--c-nibp2', 'rgba(79,200,245,0.55)'),
        band: v('--c-band', 'rgba(62,232,127,0.18)'), map: v('--text', '#e6edf3'),
        alarm: v('--danger', '#ff4d50'), warn: v('--warn', '#ffb21f'),
        grid: v('--line', '#1b2a36'), grid2: v('--line2', '#2a3e4e'), text: v('--muted', '#8494a1'), textHi: v('--text', '#e6edf3'),
        sel: v('--c-sel', 'rgba(79,200,245,0.13)'), selLine: v('--text', '#e6edf3'), osc: v('--warn', '#ffb21f'),
        paper1: v('--c-paper1', 'rgba(62,232,127,0.06)'), paper5: v('--c-paper5', 'rgba(62,232,127,0.16)'),
        gap: v('--c-gap', 'rgba(132,148,161,0.07)'), pending: v('--c-pending', 'rgba(132,148,161,0.10)'),
        lead: v('--c-lead', 'rgba(255,178,31,0.10)'), leadBar: v('--c-leadbar', 'rgba(255,178,31,0.45)'),
        ecgBar: v('--c-ecgbar', 'rgba(62,232,127,0.25)'),
        navWin: v('--c-navwin', 'rgba(230,237,243,0.12)'),
    });
}
loadColors();
const FONT = '11px -apple-system, "Segoe UI", Roboto, sans-serif';
const MONO = '11px ui-monospace, Menlo, Consolas, monospace';

const eng = () => window.holterSync || null;
const alarmName = (c) => (window.holterAlarmName ? window.holterAlarmName(c) : '0x' + c.toString(16));
const clamp = (v, a, b) => Math.max(a, Math.min(b, v));
const hms = (t) => H.fmtTime(Math.floor(t));
const hm = (t) => H.fmtTime(Math.floor(t)).slice(0, 5);

const el = {
    sess: $('hist-session'), sync: $('hist-sync'), empty: $('hist-empty'),
    prsBar: $('sync-prs-bar'), prsTxt: $('sync-prs-txt'), ecgBar: $('sync-ecg-bar'), ecgTxt: $('sync-ecg-txt'),
    strip: $('reg-prs-strip'), prs: $('reg-prs'), rate: $('reg-prs-rate'), prsRange: $('prs-range'),
    cycInfo: $('hist-cycle-info'), toEcg: $('prs-to-ecg'), nibpBody: $('hist-nibp-table').querySelector('tbody'),
    nav: $('reg-ecg-nav'), ecg: $('hist-ecg-canvas'), ecgWrap: $('ecg-wrap'), ecgTime: $('hist-ecg-time'),
    win: $('ecg-win'), gain: $('ecg-gain'), mode: $('ecg-mode'), hint: $('ecg-hint'), goto: $('ecg-goto'), osc: $('prs-osc'), events: $('hist-events'),
};

// ---------------- estado ----------------
let data = null;              // sesión cargada (loadSession)
let userPickedSession = false;
const prsView = { v0: 0, span: 60, follow: true, sel: null };   // eje "virtual" de la presión (s de ciclo)
// mode: 'filt' (0,5–40 Hz + notch 50 Hz), 'bp' (0,5–40 Hz sin notch), 'raw' (crudo menos la mediana del tramo).
// Arranca siempre en 'filt' (no se recuerda entre visitas).
const ecgView = { t: null, win: 10, gain: 1, follow: true, mode: 'filt' };     // inicio de la ventana del ECG (s, hora Holter)
const MODE_HINT = {
    filt: 'filtro 0,5–40 Hz + notch de 50 Hz, de fase cero. ● latidos detectados aquí (navegador) · ▼ latidos del detector del Holter (réplica exacta; naranjo si no coincide con su marca en la SD).',
    bp: 'filtro 0,5–40 Hz de fase cero, sin notch: la interferencia de 50 Hz de la red queda visible. ● latidos detectados aquí y ▼ latidos del detector del Holter (igual que con filtro).',
    raw: 'señal cruda del ADC, sin filtrar: solo se resta la mediana de cada tramo continuo (la deriva de la línea de base queda visible y puede salirse de la fila). ● latidos detectados aquí y ▼ latidos del detector del Holter (igual que con filtro).',
};
const MODE_LABEL = { filt: '0,5–40 Hz + notch', bp: '0,5–40 Hz sin notch', raw: 'cruda' };
let layout = { segs: [], total: 0 };
const cycCache = new Map();   // ciclo -> { dc, ac, an }
const frameCache = new Map(); // `${fkey}:${n}` -> { t, idx, s, lead }
const anchors = new Map();    // fkey -> { lo, hi } cotas de la hora de idx = 0
let ecgBuf = null;            // tramo del ECG ya filtrado
let ecgLoading = false, ecgWant = null;

// ---------------- canvas ----------------
function fit(cv) {
    const r = cv.getBoundingClientRect();
    const dpr = window.devicePixelRatio || 1;
    const w = Math.max(10, r.width || 0), h = Math.max(10, r.height || 0);
    const pw = Math.round(w * dpr), ph = Math.round(h * dpr);
    if (cv.width !== pw || cv.height !== ph) { cv.width = pw; cv.height = ph; }
    const c = cv.getContext('2d');
    c.setTransform(dpr, 0, 0, dpr, 0, 0);
    c.clearRect(0, 0, w, h);
    return { c, w, h };
}
function txt(c, s, x, y, align, color, font) {
    c.font = font || FONT; c.fillStyle = color || COL.text; c.textAlign = align || 'left'; c.textBaseline = 'alphabetic';
    c.fillText(s, x, y);
}
function vline(c, x, y0, y1) { c.beginPath(); c.moveTo(Math.round(x) + 0.5, y0); c.lineTo(Math.round(x) + 0.5, y1); c.stroke(); }
function hline(c, y, x0, x1) { c.beginPath(); c.moveTo(x0, Math.round(y) + 0.5); c.lineTo(x1, Math.round(y) + 0.5); c.stroke(); }
// Paso de las marcas de tiempo para que queden separadas al menos minPx.
function niceStep(spanS, widthPx, minPx) {
    const steps = [1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 900, 1800, 3600, 7200, 10800, 21600];
    for (const s of steps) if (widthPx * s / Math.max(1e-6, spanS) >= minPx) return s;
    return 43200;
}
// Serie y = f(k) dibujada con mín/máx por columna de píxel cuando hay más muestras que píxeles.
function drawSeries(c, get, k0, k1, xOf, yOf) {
    if (k1 <= k0) return;
    const pxPer = Math.abs(xOf(k0 + 1) - xOf(k0));
    c.beginPath();
    let pen = false;
    if (pxPer >= 0.8) {
        for (let k = k0; k < k1; k++) {
            const v = get(k);
            if (!Number.isFinite(v)) { pen = false; continue; }
            const x = xOf(k), y = yOf(v);
            if (pen) c.lineTo(x, y); else { c.moveTo(x, y); pen = true; }
        }
    } else {
        const per = Math.max(1, Math.floor(1 / pxPer));
        for (let k = k0; k < k1; k += per) {
            let lo = Infinity, hi = -Infinity;
            for (let j = k; j < Math.min(k1, k + per); j++) { const v = get(j); if (Number.isFinite(v)) { if (v < lo) lo = v; if (v > hi) hi = v; } }
            if (lo === Infinity) { pen = false; continue; }
            const x = xOf(k);
            if (pen) c.lineTo(x, yOf(lo)); else { c.moveTo(x, yOf(lo)); pen = true; }
            c.lineTo(x, yOf(hi));
        }
    }
    c.stroke();
}

// ---------------- datos de la sesión ----------------
function sessionsFromEngine() {
    const e = eng();
    if (!e) return [];
    const by = new Map();
    for (const f of e.files.values()) {
        if (!by.has(f.session)) by.set(f.session, []);
        by.get(f.session).push(f);
    }
    return [...by.entries()].sort((a, b) => b[0] - a[0]).map(([session, files]) => ({ session, files }));
}

function fillSessions() {
    const list = sessionsFromEngine();
    const cur = el.sess.value;
    el.sess.innerHTML = '';
    list.forEach((s) => {
        const o = document.createElement('option');
        o.value = String(s.session);
        o.textContent = `Sesión del ${H.fmtTime(s.session, true).slice(0, 16)}`;
        el.sess.appendChild(o);
    });
    if (cur && userPickedSession && list.some((s) => String(s.session) === cur)) el.sess.value = cur;
    return list;
}

function lowerBound(arr, v) { let a = 0, b = arr.length; while (a < b) { const m = (a + b) >> 1; if (arr[m] < v) a = m + 1; else b = m; } return a; }

// Hora del índice de muestra 0 de cada archivo: hora = ancla + idx/fs. La trama guarda la hora en segundos
// enteros, así que se acota con cada trama conocida: la primera trama de cada minuto tiene t = minuto.
function anchorOf(fkey) {
    const a = anchors.get(fkey);
    if (!a) return null;
    const hi = Math.min(a.hi, a.lo + 1);
    return (a.lo + hi) / 2;
}
function boundAnchor(fkey, t, idx, fs) {
    const a = anchors.get(fkey) || { lo: -Infinity, hi: Infinity };
    a.lo = Math.max(a.lo, t - idx / fs);
    a.hi = Math.min(a.hi, t + 1 - idx / fs);
    if (a.hi < a.lo) a.hi = a.lo + 1;   // dato inconsistente: se queda con la cota inferior
    anchors.set(fkey, a);
}

// Lo ya leído de IndexedDB por archivo (fkey). Cada refresco lee SOLO lo nuevo (getAllFrom): releer la sesión
// entera cada 4 s, con un día de registro copiado (1 440 minutos, miles de eventos), trabaría el hilo principal en
// cada refresco. Por archivo: minutos, eventos y ciclos en orden de clave, y el índice tiempo -> trama de
// ECG (fr/ix) con dónde empieza cada minuto en él (minStart), para poder rehacer el minuto en curso.
const fileCache = new Map();

async function readFileIncremental(e, f) {
    let fc = fileCache.get(f.key);
    const inc = typeof e.store.getAllFrom === 'function';
    if (!fc || !inc) {
        fc = { minutes: [], events: [], cycles: [], fr: [], ix: [], minStart: [],
               // Réplica del detector del Holter (holter_db.js): avisos de latido, FC y marcas de la SD, en orden.
               mcuB: [], mcuHr: [], mcuK: [], mcuStart: [], mcuExact: true };
        fileCache.set(f.key, fc);
    }
    const ffs = (f.header && f.header.fsHz) || 250;

    // Minutos: desde el último leído, inclusive (el minuto en curso se reescribe mientras avanza).
    const lastMin = fc.minutes.length ? fc.minutes[fc.minutes.length - 1].minute : null;
    const ms = (lastMin !== null) ? await e.store.getAllFrom('minutes', f.key, [lastMin]) : await e.store.getAll('minutes', f.key);
    ms.sort((x, y) => x.minute - y.minute);
    while (fc.minutes.length && ms.length && fc.minutes[fc.minutes.length - 1].minute >= ms[0].minute) {
        fc.minutes.pop();
        const st = fc.minStart.pop();
        fc.fr.length = st; fc.ix.length = st;
        const ms0 = fc.mcuStart.pop();
        fc.mcuB.length = ms0[0]; fc.mcuHr.length = ms0[0]; fc.mcuK.length = ms0[1];
    }
    for (const m of ms) {
        fc.minutes.push(Object.assign({ fkey: f.key }, m));
        fc.minStart.push(fc.fr.length);
        fc.mcuStart.push([fc.mcuB.length, fc.mcuK.length]);
        if (m.mcu) {
            m.mcu.b.forEach((v, i) => { fc.mcuB.push(v); fc.mcuHr.push(m.mcu.hr[i]); });
            m.mcu.k.forEach((v) => fc.mcuK.push(v));
            if (!m.mcu.exact) fc.mcuExact = false;
        }
        const idxs = m.idxs || [];
        (m.frames || []).forEach((n, i) => { fc.fr.push(n); fc.ix.push(idxs[i] !== undefined ? idxs[i] : NaN); });
        if (fc.minutes.length > 1 && idxs.length) boundAnchor(f.key, m.minute, idxs[0], ffs);
    }

    // Eventos: desde la última trama con eventos, inclusive (se reemplazan los de esa trama).
    const lastEv = fc.events.length ? fc.events[fc.events.length - 1].frame : null;
    const evs = (lastEv !== null) ? await e.store.getAllFrom('events', f.key, [lastEv]) : await e.store.getAll('events', f.key);
    if (evs.length) {
        const from = evs.reduce((m, v) => Math.min(m, v.frame), Infinity);
        while (fc.events.length && fc.events[fc.events.length - 1].frame >= from) fc.events.pop();
        evs.forEach((v) => fc.events.push(Object.assign({ fkey: f.key }, v)));
    }

    // Ciclos de presión: desde el último, inclusive (el ciclo en curso crece mientras llegan sus tramas).
    const lastCy = fc.cycles.length ? fc.cycles[fc.cycles.length - 1].first : null;
    const cys = (lastCy !== null) ? await e.store.getAllFrom('cycles', f.key, [lastCy]) : await e.store.getAll('cycles', f.key);
    if (cys.length) {
        const from = cys.reduce((m, c) => Math.min(m, c.first), Infinity);
        while (fc.cycles.length && fc.cycles[fc.cycles.length - 1].first >= from) fc.cycles.pop();
        cys.forEach((c) => fc.cycles.push(Object.assign({ fkey: f.key, header: f.header }, c)));
    }
    fc.cycles.forEach((c) => { if (!c.header) c.header = f.header; });
    return fc;
}

async function loadSession(session) {
    const e = eng();
    const files = [...e.files.values()].filter((f) => f.session === session).sort((a, b) => a.file - b.file);
    // La caché es de la sesión mostrada: lo de otras sesiones se suelta.
    const keys = new Set(files.map((f) => f.key));
    for (const k of [...fileCache.keys()]) if (!keys.has(k)) fileCache.delete(k);
    let minutes = [], events = [], cycles = [];
    const ecgIdx = new Map();
    const mcu = new Map();   // fkey -> réplica del detector del Holter { b, hr, k, exact }
    let fs = 250, ecgEnd = null, ecgStart = null;
    for (const f of files) {
        const ffs = (f.header && f.header.fsHz) || 250;
        fs = ffs;
        const fc = await readFileIncremental(e, f);
        minutes = minutes.concat(fc.minutes);
        events = events.concat(fc.events);
        cycles = cycles.concat(fc.cycles);
        const fr = fc.fr, ix = fc.ix;
        mcu.set(f.key, { b: fc.mcuB, hr: fc.mcuHr, k: fc.mcuK, exact: fc.mcuExact,
                         v4: !!(f.header && f.header.version >= 4) });
        if (fr.length && !anchors.has(f.key)) boundAnchor(f.key, (f.header && f.header.startEpoch) || session, 0, ffs);
        if (fr.length) {
            const anc = anchorOf(f.key);
            ecgIdx.set(f.key, { frames: fr, idxs: ix, fs: ffs });
            const end = anc + (ix[ix.length - 1] + 250) / ffs, st = anc + ix[0] / ffs;
            ecgEnd = ecgEnd === null ? end : Math.max(ecgEnd, end);
            ecgStart = ecgStart === null ? st : Math.min(ecgStart, st);
        }
    }
    if (files.length > 1) minutes.sort((a, b) => a.minute - b.minute);
    events.sort((a, b) => a.t - b.t);
    cycles.sort((a, b) => a.t0 - b.t0);
    const t0 = session;
    let lastT = t0;
    for (const f of files) lastT = Math.max(lastT, f.lastT || 0);
    const t1 = Math.max(t0 + 60, lastT + 1, ecgEnd || 0);
    const d = { session, files, minutes, events, cycles, ecgIdx, mcu, fs, t0, t1, lastT, ecgEnd, ecgStart };
    // El resultado del Holter de un ciclo ya resuelto no cambia: solo se busca para los nuevos o pendientes.
    cycles.forEach((c) => {
        if (!c.res || c.res.kind === 'pending') c.res = holterResult(d, c);
        c.dur = Math.max(1, c.n / ((c.header && c.header.prsFsHz) || 50));
    });
    return d;
}

// Resultado del Holter para un ciclo (eventos de la SD alrededor del ciclo).
function holterResult(d, c) {
    const near = (kinds) => d.events.find((e) => kinds.includes(e.kind) && e.t >= c.t0 - 10 && e.t <= (c.t1 || c.t0) + 30);
    const r = near([3]);
    if (r) return { kind: 'ok', map: r.v[0] / 10, sbp: r.v[1] / 10, dbp: r.v[2] / 10 };
    const ab = near([7]);
    if (ab) return { kind: 'bad', text: H.describeEvent(ab).replace(/,.*$/, '') };
    if (near([6])) return { kind: 'bad', text: 'inválida' };
    return { kind: 'pending', text: '…' };
}
const resText = (r) => (r.kind === 'ok' ? `${r.sbp.toFixed(0)}/${r.dbp.toFixed(0)} (${r.map.toFixed(0)})` : r.text);

// ---------------- pendiente de la presión (tasa de inflado y desinflado) ----------------
// Se mide como el control del Holter: regresión lineal sobre 2 s (NIBP_DEFLATE_RATE_WINDOW_S), aquí centrada (a
// posteriori, sin retardo). Una ventana de 2 s promedia las oscilaciones del pulso; una más corta las mostraría
// como si fueran inestabilidad del control.
const RATE_WIN_S = 2;
const DEFLATE_TARGET = 3;        // NIBP_DEFLATE_RATE_TARGET del Holter (mmHg/s)
const DEFLATE_TOL = 0.5;         // banda de "en meta" para la estadística
function rateAnalysis(mmhg, peakIdx, endIdx, fs) {
    const n = mmhg.length, half = Math.round(RATE_WIN_S * fs / 2);
    const rate = new Float32Array(n).fill(NaN);
    const S0 = new Float64Array(n + 1), S1 = new Float64Array(n + 1);
    for (let k = 0; k < n; k++) { S0[k + 1] = S0[k] + mmhg[k]; S1[k + 1] = S1[k] + k * mmhg[k]; }
    const den = half * (half + 1) * (2 * half + 1) / 3;   // Σ j², j = -half..half
    for (let i = half; i < n - half; i++) {
        const a = i - half, b = i + half + 1;
        rate[i] = ((S1[b] - S1[a]) - i * (S0[b] - S0[a])) / den * fs;
    }
    // Inflado: desde que la manga pasa de 5 mmHg hasta el máximo. Tasa "de régimen": entre 20 mmHg y 15 bajo el
    // máximo (fuera del arranque suave y de la aproximación).
    let inflStart = peakIdx;
    while (inflStart > 0 && mmhg[inflStart - 1] > 5) inflStart--;
    const infl = [];
    for (let k = inflStart; k < peakIdx; k++) if (mmhg[k] >= 20 && mmhg[k] <= mmhg[peakIdx] - 15 && Number.isFinite(rate[k])) infl.push(rate[k]);
    // Desinflado: del máximo (incluye la retención y el arranque suave) hasta los 40 mmHg. Régimen: desde 1 s
    // después de alcanzar por primera vez la meta, hasta 1 s antes del final.
    const end = Math.min(endIdx, n);
    let reach = -1;
    for (let k = peakIdx; k < end; k++) if (-rate[k] >= DEFLATE_TARGET - DEFLATE_TOL) { reach = k; break; }
    const defl = [];
    if (reach >= 0) for (let k = reach + fs; k < end - fs; k++) if (Number.isFinite(rate[k])) defl.push(-rate[k]);
    const mean = (v) => v.reduce((s, x) => s + x, 0) / v.length;
    const res = { rate, inflStart, peakIdx, endIdx: end, infl: null, defl: null };
    if (infl.length) res.infl = { mean: mean(infl), dur: (peakIdx - inflStart) / fs };
    if (defl.length >= fs) {
        const m = mean(defl);
        res.defl = { mean: m, sd: Math.sqrt(mean(defl.map((x) => (x - m) ** 2))),
                     inTol: defl.filter((x) => Math.abs(x - DEFLATE_TARGET) <= DEFLATE_TOL).length / defl.length,
                     maxErr: Math.max(...defl.map((x) => Math.abs(x - DEFLATE_TARGET))),
                     softStart: reach >= 0 ? (reach - peakIdx) / fs : null };
    }
    return res;
}
const fmt1 = (v, d = 1) => v.toFixed(d).replace('.', ',');
const inflText = (ra) => (ra && ra.infl ? `${fmt1(ra.infl.mean)} mmHg/s en ${fmt1(ra.infl.dur)} s` : '--');
const deflStabText = (ra) => (ra && ra.defl ? `DE ${fmt1(ra.defl.sd, 2)} · ${Math.round(ra.defl.inTol * 100)} % en meta` : '--');

async function cycleData(c) {
    // Una entrada por ciclo (no por largo): el ciclo en curso crece y cada largo nuevo dejaría otra entrada.
    const k = `${c.fkey}:${c.first}`;
    const hit = cycCache.get(k);
    if (hit && hit.n === c.n) return hit;
    const bufs = await eng().store.getFrames(c.fkey, c.frames);
    const dc = [], ac = [];
    bufs.forEach((b) => { if (!b) return; const s = H.prsSamples(new Uint8Array(b)); dc.push(...s.dc); ac.push(...s.ac); });
    let an = null;
    try { an = H.analyzeCycle(dc, ac, c.header); } catch (err) { an = null; }
    // Oscilaciones: AC sin su mediana, normalizadas al p99 del ciclo.
    const med = H.median(ac.length ? ac : [0]);
    const absd = ac.map((v) => Math.abs(v - med)).sort((a, b) => a - b);
    const scale = Math.max(1, absd[Math.floor(absd.length * 0.99)] || 1);
    const r = { n: c.n, dc, ac, an, oscMed: med, oscScale: scale,
                ra: an ? rateAnalysis(an.mmhg, an.peakIdx, an.endIdx, (c.header && c.header.prsFsHz) || 50) : null };
    cycCache.set(k, r);
    return r;
}
const localText = (an) => (!an ? '--' : an.est.status === 'ok'
    ? `${an.est.sbp.toFixed(0)}/${an.est.dbp.toFixed(0)} (${an.est.map.toFixed(0)})` : an.est.status);

// Lleva el ECG y la presión a la hora t.
function goToTime(t) {
    setEcgT(t - ecgView.win / 2, false);
    if (data && data.cycles.length) {
        let best = 0;
        data.cycles.forEach((cy, i) => { if (Math.abs(cy.t0 + cy.dur / 2 - t) < Math.abs(data.cycles[best].t0 + data.cycles[best].dur / 2 - t)) best = i; });
        selectCycle(best, true);
    }
}

// ============================================================
//  Presión completa: eje "virtual" con los tiempos entre ciclos comprimidos
// ============================================================
const GAP_V = 8;                        // segundos virtuales que ocupa cada separador
const PP = { l: 40, r: 12, t: 22, b: 22 };

function buildLayout() {
    const segs = [];
    let v = 0;
    (data ? data.cycles : []).forEach((cy, i) => {
        if (i > 0) {
            const prev = data.cycles[i - 1];
            segs.push({ gap: true, v0: v, v1: v + GAP_V, real: cy.t0 - (prev.t0 + prev.dur) });
            v += GAP_V;
        }
        segs.push({ gap: false, i, cy, v0: v, v1: v + cy.dur });
        v += cy.dur;
    });
    layout = { segs, total: v };
}
const cycSeg = (i) => layout.segs.find((s) => !s.gap && s.i === i);

function clampPrsView() {
    const total = Math.max(layout.total, 1);
    prsView.span = clamp(prsView.span, 8, Math.max(60, total + 6));
    prsView.v0 = clamp(prsView.v0, -prsView.span * 0.5, Math.max(-prsView.span * 0.5, total - prsView.span * 0.5));
}
function fitCycle(i) {
    const s = cycSeg(i);
    if (!s) return;
    const dur = s.v1 - s.v0;
    prsView.span = Math.max(30, dur + 6);
    prsView.v0 = s.v0 - (prsView.span - dur) / 2;
    clampPrsView();
}
function fitAll() { prsView.span = Math.max(60, layout.total + 6); prsView.v0 = -3; prsView.follow = false; clampPrsView(); }
function followLast() {
    prsView.follow = true;
    if (!data || !data.cycles.length) return;
    prsView.sel = data.cycles.length - 1;
    fitCycle(prsView.sel);
}

function prsPlot() { const r = el.prs.getBoundingClientRect(); return { x: r.left + PP.l, w: Math.max(10, r.width - PP.l - PP.r) }; }

async function drawPrs() {
    const { c, w, h } = fit(el.prs);
    if (!data || !data.cycles.length) {
        txt(c, data ? 'Todavía no hay ciclos de presión copiados en esta sesión' : 'Sin datos de la sesión', w / 2, h / 2, 'center');
        el.prsRange.textContent = '';
        return;
    }
    const pw = Math.max(20, w - PP.l - PP.r), ph = Math.max(20, h - PP.t - PP.b);
    const X = (v) => PP.l + (v - prsView.v0) / prsView.span * pw;
    const vis = layout.segs.filter((s) => s.v1 > prsView.v0 && s.v0 < prsView.v0 + prsView.span);
    // Muestras de los ciclos visibles (se cargan una vez y quedan en caché).
    const need = vis.filter((s) => !s.gap);
    const loaded = new Map();
    for (const s of need) loaded.set(s.i, await cycleData(s.cy));
    // Escala vertical común
    let pmax = 200;
    for (const v of loaded.values()) if (v.an) pmax = Math.max(pmax, v.an.peakMmhg + 10);
    pmax = Math.ceil(pmax / 20) * 20;
    const Y = (p) => PP.t + (1 - clamp(p, -5, pmax) / pmax) * ph;
    // Redibujo tras la espera: el canvas pudo cambiar
    const g = fit(el.prs).c;
    g.strokeStyle = COL.grid; g.lineWidth = 1;
    for (let p = 0; p <= pmax; p += 20) {
        g.globalAlpha = p % 40 === 0 ? 1 : 0.5;
        hline(g, Y(p), PP.l, w - PP.r);
        if (p % 40 === 0) txt(g, String(p), PP.l - 6, Y(p) + 4, 'right');
    }
    g.globalAlpha = 1;
    txt(g, 'mmHg', 4, 12, 'left');
    g.save();
    g.beginPath(); g.rect(PP.l, 0, pw, h); g.clip();
    const step = niceStep(prsView.span, pw, 80);
    for (const s of vis) {
        const x0 = X(s.v0), x1 = X(s.v1);
        if (s.gap) {
            g.fillStyle = COL.gap; g.fillRect(x0, PP.t, x1 - x0, ph);
            g.strokeStyle = COL.grid2; g.setLineDash([2, 3]); vline(g, x0, PP.t, h - PP.b); vline(g, x1, PP.t, h - PP.b); g.setLineDash([]);
            if (x1 - x0 > 26) {
                const mins = s.real / 60;
                const lbl = mins >= 90 ? `+${(mins / 60).toFixed(1).replace('.', ',')} h` : (mins >= 1 ? `+${Math.round(mins)} min` : `+${Math.round(s.real)} s`);
                g.save(); g.translate((x0 + x1) / 2, PP.t + ph / 2); g.rotate(-Math.PI / 2);
                txt(g, lbl, 0, 4, 'center', COL.text); g.restore();
            }
            continue;
        }
        const cy = s.cy, d = loaded.get(s.i);
        const fsP = (cy.header && cy.header.prsFsHz) || 50;
        if (prsView.sel === s.i) { g.fillStyle = COL.sel; g.fillRect(x0, PP.t - 18, x1 - x0, ph + 18); }
        // Marcas de hora real dentro del ciclo
        g.strokeStyle = COL.grid; g.lineWidth = 1;
        for (let t = Math.ceil(cy.t0 / step) * step; t <= cy.t0 + cy.dur; t += step) {
            const x = X(s.v0 + (t - cy.t0));
            vline(g, x, PP.t, h - PP.b);
            txt(g, step < 60 ? hms(t) : hm(t), x, h - 6, 'center');
        }
        // Encabezado del ciclo
        {
            // Rótulo del ciclo: completo si cabe, solo el resultado si no, nada si tampoco.
            const r = cy.res, room = Math.min(x1, w - PP.r) - Math.max(x0, PP.l) - 8;
            const full = `${hm(cy.t0)} · ${r.kind === 'ok' ? resText(r) + ' mmHg' : r.text}`, short = r.kind === 'ok' ? resText(r) : r.text;
            g.font = FONT;
            const fits = (str) => { const m = g.measureText ? g.measureText(str) : null; return m && typeof m.width === 'number' ? m.width <= room : str.length * 6.2 <= room; };
            const lbl = fits(full) ? full : (fits(short) ? short : '');
            if (lbl) txt(g, lbl, Math.max(x0 + 4, PP.l + 2), PP.t - 7, 'left', r.kind === 'ok' ? COL.nibp : (r.kind === 'bad' ? COL.warn : COL.text));
        }
        if (!d || !d.an) { txt(g, 'sin datos del ciclo', (x0 + x1) / 2, PP.t + ph / 2, 'center'); continue; }
        const kx = (k) => X(s.v0 + k / fsP);
        const kVis0 = Math.max(0, Math.floor((prsView.v0 - s.v0) * fsP) - 1);
        const kVis1 = Math.min(d.an.mmhg.length, Math.ceil((prsView.v0 + prsView.span - s.v0) * fsP) + 1);
        // Oscilaciones en la franja inferior
        if (el.osc.checked && d.ac.length) {
            const base = PP.t + ph * 0.86, amp = ph * 0.11;
            g.strokeStyle = COL.osc; g.lineWidth = 1; g.globalAlpha = 0.85;
            drawSeries(g, (k) => (d.ac[k] - d.oscMed) / d.oscScale, kVis0, Math.min(kVis1, d.ac.length), kx, (v) => base - clamp(v, -1.2, 1.2) * amp);
            g.globalAlpha = 1;
        }
        // Resultado del Holter: PAS, PAM y PAD sobre el ciclo
        const r = cy.res;
        if (r.kind === 'ok') {
            [['PAS', r.sbp, COL.nibp], ['PAM', r.map, COL.map], ['PAD', r.dbp, COL.nibp2]].forEach(([lbl, p, col]) => {
                g.strokeStyle = col; g.lineWidth = 1; g.setLineDash([5, 4]); hline(g, Y(p), x0, x1); g.setLineDash([]);
                if (x1 - x0 > 90) txt(g, `${lbl} ${p.toFixed(0)}`, Math.min(x1, w - PP.r) - 4, Y(p) - 3, 'right', col);
            });
        }
        // Presión de manga
        g.strokeStyle = COL.nibp; g.lineWidth = 1.6;
        drawSeries(g, (k) => d.an.mmhg[k], kVis0, kVis1, kx, Y);
    }
    g.restore();
    const ci = vis.filter((s) => !s.gap).map((s) => s.i);
    el.prsRange.textContent = ci.length
        ? `Ciclo${ci.length > 1 ? 's' : ''} ${ci[0] + 1}${ci.length > 1 ? '–' + (ci[ci.length - 1] + 1) : ''} de ${data.cycles.length} · tiempo entre ciclos comprimido`
        : `${data.cycles.length} ciclos · tiempo entre ciclos comprimido`;
    drawStrip(ci);
    drawRate(vis, loaded);
}

// Pendiente de la presión con el mismo eje (comprimido) que el gráfico de presión: arriba la tasa de inflado, abajo la
// velocidad de desinflado (positiva) con la meta y su banda. Un control estable se ve como una línea plana dentro de la
// banda; una oscilación del lazo, como una ondulación lenta (período de varios segundos).
function drawRate(vis, loaded) {
    const { c, w, h } = fit(el.rate);
    if (!data || !data.cycles.length) return;
    const pw = Math.max(20, w - PP.l - PP.r);
    const X = (v) => PP.l + (v - prsView.v0) / prsView.span * pw;
    const top = 8, bot = h - 18, split = top + (bot - top) * 0.38;
    let iMax = 25;
    for (const d of loaded.values()) if (d && d.ra) for (let k = d.ra.inflStart; k < d.ra.peakIdx; k++) if (Number.isFinite(d.ra.rate[k])) iMax = Math.max(iMax, d.ra.rate[k]);
    iMax = Math.ceil(iMax / 10) * 10;
    const DMAX = 6;
    const Yi = (r) => split - 6 - clamp(r, 0, iMax) / iMax * (split - 6 - top);
    const Yd = (r) => bot - clamp(r, 0, DMAX) / DMAX * (bot - split - 6);
    // Ejes y banda de la meta
    c.lineWidth = 1;
    c.strokeStyle = COL.grid;
    [0, iMax / 2, iMax].forEach((v) => { hline(c, Yi(v), PP.l, w - PP.r); txt(c, String(v), PP.l - 6, Yi(v) + 4, 'right'); });
    [0, 1.5, 3, 4.5, 6].forEach((v) => { hline(c, Yd(v), PP.l, w - PP.r); if (v % 3 === 0) txt(c, String(v), PP.l - 6, Yd(v) + 4, 'right'); });
    c.fillStyle = COL.band; c.fillRect(PP.l, Yd(DEFLATE_TARGET + DEFLATE_TOL), pw, Yd(DEFLATE_TARGET - DEFLATE_TOL) - Yd(DEFLATE_TARGET + DEFLATE_TOL));
    c.strokeStyle = COL.ecg; c.setLineDash([5, 4]); hline(c, Yd(DEFLATE_TARGET), PP.l, w - PP.r); c.setLineDash([]);
    c.strokeStyle = COL.grid2; hline(c, split, 0, w);
    txt(c, 'inflado', w - PP.r - 4, top + 10, 'right', COL.warn);
    txt(c, 'desinflado', w - PP.r - 4, split + 14, 'right', COL.nibp);
    c.save();
    c.beginPath(); c.rect(PP.l, 0, pw, h); c.clip();
    for (const s of vis) {
        const x0 = X(s.v0), x1 = X(s.v1);
        if (s.gap) {
            c.fillStyle = COL.gap; c.fillRect(x0, top, x1 - x0, bot - top);
            continue;
        }
        if (prsView.sel === s.i) { c.fillStyle = COL.sel; c.fillRect(x0, top, x1 - x0, bot - top); }
        const d = loaded.get(s.i);
        if (!d || !d.ra) continue;
        const fsP = (s.cy.header && s.cy.header.prsFsHz) || 50, ra = d.ra;
        const kx = (k) => X(s.v0 + k / fsP);
        const k0 = Math.max(0, Math.floor((prsView.v0 - s.v0) * fsP) - 1), k1 = Math.ceil((prsView.v0 + prsView.span - s.v0) * fsP) + 1;
        c.lineWidth = 1.4;
        c.strokeStyle = COL.warn;
        drawSeries(c, (k) => ra.rate[k], Math.max(k0, ra.inflStart), Math.min(k1, ra.peakIdx + 1), kx, Yi);
        c.strokeStyle = COL.nibp;
        drawSeries(c, (k) => -ra.rate[k], Math.max(k0, ra.peakIdx), Math.min(k1, ra.endIdx), kx, Yd);
        if (ra.defl && x1 - x0 > 110) {
            txt(c, `${fmt1(ra.defl.mean, 2)} ± ${fmt1(ra.defl.sd, 2)}`, Math.min(x1, w - PP.r) - 4, bot - 4, 'right', COL.textHi, MONO);
        }
        if (ra.infl && x1 - x0 > 110) {
            txt(c, `${fmt1(ra.infl.mean)}`, Math.max(x0, PP.l) + 4, Yi(ra.infl.mean) - 4, 'left', COL.warn, MONO);
        }
    }
    c.restore();
}

function drawStrip(visIdx) {
    const { c, w, h } = fit(el.strip);
    if (!data) return;
    const L = PP.l, R = PP.r;
    const X = (t) => L + (t - data.t0) / (data.t1 - data.t0) * (w - L - R);
    const step = niceStep(data.t1 - data.t0, w - L - R, 70);
    c.strokeStyle = COL.grid; c.lineWidth = 1;
    for (let t = Math.ceil(data.t0 / step) * step; t <= data.t1; t += step) { vline(c, X(t), 0, h - 14); txt(c, step < 60 ? hms(t) : hm(t), X(t), h - 3, 'center'); }
    txt(c, 'Sesión', 4, 14, 'left');
    if (visIdx && visIdx.length) {
        const a = data.cycles[visIdx[0]], b = data.cycles[visIdx[visIdx.length - 1]];
        c.fillStyle = COL.sel; c.fillRect(X(a.t0) - 4, 2, Math.max(8, X(b.t0 + b.dur) - X(a.t0) + 8), h - 18);
    }
    data.cycles.forEach((cy, i) => {
        const x0 = X(cy.t0), x1 = Math.max(x0 + 3, X(cy.t0 + cy.dur));
        c.fillStyle = cy.res.kind === 'ok' ? COL.nibp : (cy.res.kind === 'bad' ? COL.warn : COL.text);
        c.fillRect(x0, 8, x1 - x0, h - 30);
        if (i === prsView.sel) { c.strokeStyle = COL.selLine; c.lineWidth = 1.5; c.strokeRect(x0 - 2, 5, x1 - x0 + 4, h - 24); }
    });
}

function selectCycle(i, center) {
    if (!data || !data.cycles[i]) return;
    prsView.sel = i;
    prsView.follow = i === data.cycles.length - 1 && prsView.follow;
    if (center) {
        const s = cycSeg(i);
        if (s && (s.v0 < prsView.v0 || s.v1 > prsView.v0 + prsView.span)) fitCycle(i);
    }
    drawPrs(); showCycleInfo(); markTableRow();
}

async function showCycleInfo() {
    if (!data || prsView.sel === null || !data.cycles[prsView.sel]) { el.cycInfo.textContent = ''; el.toEcg.classList.add('hidden'); return; }
    const cy = data.cycles[prsView.sel];
    const d = await cycleData(cy);
    const an = d.an;
    const rate = an && Number.isFinite(an.rate) ? an.rate.toFixed(2).replace('.', ',') : '--';
    el.cycInfo.textContent = `${H.fmtTime(cy.t0, true)} · Holter: ${resText(cy.res)} · Local: ${localText(an)}` +
        (an ? ` · máx. ${an.peakMmhg.toFixed(0)} mmHg · desinflado ${rate} mmHg/s · cero ${an.zeroMv.toFixed(1)} mV` : '') +
        (d.ra ? ` · inflado ${inflText(d.ra)}` +
            (d.ra.defl ? ` · desinflado en régimen ${fmt1(d.ra.defl.mean, 2)} ± ${fmt1(d.ra.defl.sd, 2)} mmHg/s, ` +
                `${Math.round(d.ra.defl.inTol * 100)} % en ${DEFLATE_TARGET} ± ${fmt1(DEFLATE_TOL)}, error máx. ${fmt1(d.ra.defl.maxErr, 2)}` +
                (d.ra.defl.softStart !== null ? `, llega a la meta en ${fmt1(d.ra.defl.softStart)} s` : '') : '') : '');
    el.toEcg.classList.toggle('hidden', !data.ecgEnd);
}

el.toEcg.addEventListener('click', async () => {
    if (!data || prsView.sel === null) return;
    const cy = data.cycles[prsView.sel];
    const d = await cycleData(cy);
    const fsP = (cy.header && cy.header.prsFsHz) || 50;
    const tPeak = cy.t0 + (d.an ? d.an.peakIdx / fsP : 0);
    ecgView.win = Math.max(ecgView.win, 30); el.win.value = String(ecgView.win);
    setEcgT(tPeak - 5, false);    // desde un poco antes del inicio del desinflado
    el.ecg.scrollIntoView && el.ecg.scrollIntoView({ behavior: 'smooth', block: 'center' });
});

// --- interacción con la presión ---
function prsZoom(f, atV) {
    const c = atV === undefined ? prsView.v0 + prsView.span / 2 : atV;
    const frac = (c - prsView.v0) / prsView.span;
    prsView.span *= f; clampPrsView();
    prsView.v0 = c - frac * prsView.span; clampPrsView();
    prsView.follow = false; drawPrs();
}
function prsPan(dv) { prsView.v0 += dv; prsView.follow = false; clampPrsView(); drawPrs(); }

dragPan(el.prs, {
    move: (dx) => prsPan(-dx * prsView.span / prsPlot().w),
    click: (x) => {
        const v = prsView.v0 + (x - prsPlot().x) / prsPlot().w * prsView.span;
        const s = layout.segs.find((q) => !q.gap && v >= q.v0 - 1 && v <= q.v1 + 1);
        if (s) selectCycle(s.i, false);
    },
});
const prsWheel = (ev) => {
    if (!data) return;
    const p = prsPlot();
    if (ev.ctrlKey || ev.metaKey) {
        ev.preventDefault();
        prsZoom(ev.deltaY > 0 ? 1.25 : 0.8, prsView.v0 + (ev.clientX - p.x) / p.w * prsView.span);
    } else if (ev.shiftKey || Math.abs(ev.deltaX) > Math.abs(ev.deltaY)) {
        ev.preventDefault();
        prsPan((ev.shiftKey ? ev.deltaY : ev.deltaX) * prsView.span / p.w);
    }
};
el.prs.addEventListener('wheel', prsWheel, { passive: false });
// El gráfico de pendiente comparte el eje con el de presión: se mueve y se elige el ciclo igual.
el.rate.addEventListener('wheel', prsWheel, { passive: false });
dragPan(el.rate, {
    move: (dx) => prsPan(-dx * prsView.span / prsPlot().w),
    click: (x) => {
        const v = prsView.v0 + (x - prsPlot().x) / prsPlot().w * prsView.span;
        const s = layout.segs.find((q) => !q.gap && v >= q.v0 - 1 && v <= q.v1 + 1);
        if (s) selectCycle(s.i, false);
    },
});
el.prs.addEventListener('keydown', (ev) => {
    const k = ev.key;
    if (k === 'ArrowLeft') prsPan(-prsView.span * 0.2);
    else if (k === 'ArrowRight') prsPan(prsView.span * 0.2);
    else if (k === '+' || k === '=') prsZoom(0.8);
    else if (k === '-') prsZoom(1.25);
    else if (k === 'Home') { prsView.v0 = -3; prsView.follow = false; clampPrsView(); drawPrs(); }
    else if (k === 'End') { followLast(); drawPrs(); showCycleInfo(); markTableRow(); }
    else return;
    ev.preventDefault();
});
dragPan(el.strip, {
    move: null,
    click: (x) => {
        if (!data || !data.cycles.length) return;
        const r = el.strip.getBoundingClientRect();
        const t = data.t0 + (x - r.left - PP.l) / Math.max(1, r.width - PP.l - PP.r) * (data.t1 - data.t0);
        let best = 0;
        data.cycles.forEach((cy, i) => { if (Math.abs(cy.t0 - t) < Math.abs(data.cycles[best].t0 - t)) best = i; });
        selectCycle(best, true);
    },
});
$('prs-prev').addEventListener('click', () => {
    if (!data || !data.cycles.length) return;
    selectCycle(prsView.sel === null ? data.cycles.length - 1 : Math.max(0, prsView.sel - 1), false); fitCycle(prsView.sel); prsView.follow = false; drawPrs();
});
$('prs-next').addEventListener('click', () => {
    if (!data || !data.cycles.length) return;
    const i = prsView.sel === null ? 0 : Math.min(data.cycles.length - 1, prsView.sel + 1);
    selectCycle(i, false); fitCycle(i); prsView.follow = i === data.cycles.length - 1; drawPrs();
});
$('prs-zoom-in').addEventListener('click', () => prsZoom(0.67));
$('prs-zoom-out').addEventListener('click', () => prsZoom(1.5));
$('prs-fit').addEventListener('click', () => { fitAll(); drawPrs(); });
$('prs-last').addEventListener('click', () => { followLast(); drawPrs(); showCycleInfo(); markTableRow(); });
el.osc.addEventListener('change', () => drawPrs());

// --- tabla de ciclos ---
let tableSig = '';
async function fillNibp() {
    if (!data) { el.nibpBody.innerHTML = ''; tableSig = ''; return; }
    const sig = data.session + ':' + data.cycles.map((c) => `${c.first}.${c.n}.${c.res.kind}`).join(',');
    if (sig === tableSig) { markTableRow(); return; }
    tableSig = sig;
    const rows = [];
    for (let i = data.cycles.length - 1; i >= 0; i--) {
        const cy = data.cycles[i];
        const d = await cycleData(cy);
        const an = d.an;
        const tr = document.createElement('tr');
        tr.dataset.i = String(i);
        const cells = [hms(cy.t0), resText(cy.res), localText(an),
            an ? `${an.peakMmhg.toFixed(0)} mmHg` : '--',
            an && Number.isFinite(an.rate) ? `${an.rate.toFixed(2).replace('.', ',')} mmHg/s` : '--',
            inflText(d.ra), deflStabText(d.ra)];
        cells.forEach((v, k) => {
            const td = document.createElement('td');
            td.textContent = v;
            if (k === 1) td.className = cy.res.kind === 'ok' ? 'hol' : (cy.res.kind === 'bad' ? 'bad' : '');
            tr.appendChild(td);
        });
        const td = document.createElement('td');
        const b = document.createElement('button');
        b.type = 'button'; b.className = 'btn-secondary btn-small'; b.textContent = 'Ver';
        b.addEventListener('click', () => { selectCycle(i, false); fitCycle(i); prsView.follow = false; drawPrs(); });
        td.appendChild(b); tr.appendChild(td);
        rows.push(tr);
    }
    el.nibpBody.innerHTML = '';
    rows.forEach((r) => el.nibpBody.appendChild(r));
    if (!data.cycles.length) el.nibpBody.innerHTML = '<tr><td colspan="8">Sin ciclos de presión copiados todavía</td></tr>';
    markTableRow();
}
function markTableRow() {
    [...el.nibpBody.querySelectorAll('tr')].forEach((tr) => tr.classList.toggle('row-sel', tr.dataset.i === String(prsView.sel)));
}

// ============================================================
//  ECG completo
// ============================================================
const EP = { l: 8, r: 8, t: 6, rowH: 190, label: 14 };

function ecgLimits() {
    if (!data) return [0, 0];
    const lo = data.ecgStart !== null ? data.ecgStart : data.t0;
    const hi = data.ecgEnd !== null ? data.ecgEnd : data.t1;
    return [lo, Math.max(lo, hi - ecgView.win)];
}
function setEcgT(t, follow) {
    if (!data) return;
    const [lo, hi] = ecgLimits();
    ecgView.t = clamp(t, lo, hi);
    ecgView.follow = !!follow || ecgView.t >= hi - 0.5;
    drawNav(); drawEcg(); ensureEcg();
}

// Una sola fila para cualquier ventana: cambiar la ventana es un zoom en el tiempo (de 5 s a 5 min), así se
// recorre el pasado rápido arrastrando o con ◀ ▶, aunque con ventanas largas el trazo se vea comprimido.
function rowsOf(win) { return { rows: 1, rowSec: win }; }

// --- carga y filtrado del tramo ---
async function getFrame(fkey, n) {
    const k = fkey + ':' + n;
    if (frameCache.has(k)) return frameCache.get(k);
    return null;
}
async function loadEcgRange(ta, tb) {
    const fs = data.fs, n = Math.max(1, Math.round((tb - ta) * fs));
    const raw = new Float32Array(n).fill(NaN), lead = new Uint8Array(n);
    for (const [fkey, ix] of data.ecgIdx) {
        let anc = anchorOf(fkey);
        const idxA = (ta - anc) * ix.fs - 250, idxB = (tb - anc) * ix.fs;
        const a = lowerBound(ix.idxs, idxA);
        const want = [];
        for (let j = a; j < ix.idxs.length && ix.idxs[j] < idxB; j++) want.push(ix.frames[j]);
        const miss = [];
        for (const fn of want) if (!(await getFrame(fkey, fn))) miss.push(fn);
        if (miss.length) {
            const bufs = await eng().store.getFrames(fkey, miss);
            bufs.forEach((b, i) => {
                if (!b) return;
                const u8 = new Uint8Array(b);
                const fi = H.frameInfo(u8);
                if (fi.type !== H.T.ECG) return;
                const mk = H.ecgSamplesMarked(u8);   // código, electrodo suelto por muestra (v4) y marcas de latido del Holter
                frameCache.set(fkey + ':' + miss[i], { t: fi.t, idx: fi.idx, s: mk.code, ls: mk.lead,
                                                       lead: (fi.flags & H.FLAG.LEADOFF) !== 0 });
                boundAnchor(fkey, fi.t, fi.idx, ix.fs);
            });
            if (frameCache.size > 2400) { let k = 0; for (const key of frameCache.keys()) { frameCache.delete(key); if (++k >= 600) break; } }
        }
        anc = anchorOf(fkey);
        const v4 = !!(data.mcu && data.mcu.get(fkey) && data.mcu.get(fkey).v4);
        for (const fn of want) {
            const f = frameCache.get(fkey + ':' + fn);
            if (!f) continue;
            const p0 = Math.round((anc + f.idx / ix.fs - ta) * fs);
            for (let i = 0; i < f.s.length; i++) {
                const p = p0 + i;
                if (p < 0 || p >= n) continue;
                raw[p] = f.s[i] === H.NO_DATA ? NaN : f.s[i];
                lead[p] = (v4 ? f.ls[i] : f.lead) ? 1 : 0;   // v4: electrodo suelto muestra a muestra
            }
        }
    }
    // Por tramo continuo: detector de latidos sobre el crudo y su ajuste al pico de la señal FILTRADA (siempre, así
    // los ● no cambian con el modo); lo que se dibuja depende del modo elegido. Filtros y detector: los de holter_db.js.
    const mode = ecgView.mode;
    const y = new Float32Array(n).fill(NaN);
    const yf = new Float32Array(n).fill(NaN);   // siempre la filtrada: ahí se ubica la R de los latidos del Holter
    const beats = [];
    let i = 0;
    while (i < n) {
        if (!Number.isFinite(raw[i])) { i++; continue; }
        let j = i;
        while (j < n && Number.isFinite(raw[j])) j++;
        if (j - i >= fs) {
            const seg = Array.from(raw.subarray(i, j));
            const yy = H.filtfilt(() => H.ecgDisplayChain(fs), seg);
            yf.set(yy, i);
            if (mode === 'filt') y.set(yy, i);
            else if (mode === 'bp') y.set(H.filtfilt(() => H.ecgDisplayChain(fs, false), seg), i);
            else {
                // Crudo: sin la mediana del tramo, o el offset de media escala del ADC rompe el auto-escalado.
                const med = H.median(seg);
                y.set(seg.map((v) => v - med), i);
            }
            const det = new H.QrsDetector(fs);
            const half = Math.round(0.06 * fs);
            for (let k = 0; k < seg.length; k++) {
                const r = det.push(seg[k]);
                if (r === null) continue;
                let best = r;
                for (let q = Math.max(0, r - half); q < Math.min(yy.length, r + half); q++) if (Math.abs(yy[q]) > Math.abs(yy[best])) best = q;
                if (!lead[i + best]) beats.push(i + best);
            }
        }
        i = j;
    }
    beats.sort((a, b) => a - b);
    const mcu = mcuBeatsIn(ta, tb, fs, n, yf);
    // Escala automática estable para todo el tramo: altura típica del QRS.
    let amp = 0;
    if (beats.length >= 3) amp = H.median(beats.map((b) => Math.abs(y[b])));
    if (!(amp > 0)) {
        const v = []; for (let k = 0; k < n; k += 5) if (Number.isFinite(y[k])) v.push(Math.abs(y[k]));
        v.sort((a, b) => a - b); amp = v.length ? v[Math.floor(v.length * 0.99)] : 1;
    }
    return { ta, tb, fs, y, lead, beats, mcu, amp: amp || 1, ecgEnd: data.ecgEnd, session: data.session, mode };
}

// Latidos del detector del HOLTER en [ta, tb): los de la réplica exacta (holter_db.js, McuEcgReplica) ubicados en la
// R (aviso - MCU_R_OFFSET, ajustado al máximo de la señal filtrada a ±60 ms) y, con archivos v4, comparados con las
// marcas que el propio Holter dejó en la SD: st 'ok' (réplica = Holter), 'rep' (solo réplica), 'hw' (solo Holter),
// 'na' (archivo sin marcas: firmware anterior).
function mcuBeatsIn(ta, tb, fs, n, yf) {
    const out = { list: [], exact: true, v4: true, any: false };
    if (!data.mcu) return out;
    const half = Math.round(0.06 * fs);
    const place = (anc, d, ffs) => {
        const c = Math.round((anc + (d - H.MCU_R_OFFSET) / ffs - ta) * fs);
        let best = c;
        for (let q = Math.max(0, c - half); q < Math.min(n, c + half + 1); q++) {
            if (Number.isFinite(yf[q]) && (!Number.isFinite(yf[best]) || Math.abs(yf[q]) > Math.abs(yf[best]))) best = q;
        }
        return best;
    };
    for (const [fkey, ix] of data.ecgIdx) {
        const rep = data.mcu.get(fkey);
        if (!rep) continue;
        out.any = true;
        if (!rep.exact) out.exact = false;
        if (!rep.v4) out.v4 = false;
        const anc = anchorOf(fkey);
        const lo = (ta - anc) * ix.fs + H.MCU_R_OFFSET - 1, hi = (tb - anc) * ix.fs + H.MCU_R_OFFSET;
        const ks = new Set();
        for (let j = lowerBound(rep.k, lo); j < rep.k.length && rep.k[j] < hi; j++) ks.add(rep.k[j]);
        const bs = new Set();
        for (let j = lowerBound(rep.b, lo); j < rep.b.length && rep.b[j] < hi; j++) {
            const d = rep.b[j];
            bs.add(d);
            out.list.push({ p: place(anc, d, ix.fs), hr: rep.hr[j], st: rep.v4 ? (ks.has(d) ? 'ok' : 'rep') : 'na' });
        }
        ks.forEach((d) => { if (!bs.has(d)) out.list.push({ p: place(anc, d, ix.fs), hr: 0, st: 'hw' }); });
    }
    out.list.sort((a, b) => a.p - b.p);
    return out;
}
function ensureEcg() {
    if (!data || ecgView.t === null || !data.ecgEnd) return;
    const need0 = ecgView.t - 1, need1 = ecgView.t + ecgView.win;
    const stale = ecgBuf && (ecgBuf.session !== data.session || ecgBuf.mode !== ecgView.mode ||
                             (need1 > ecgBuf.ecgEnd && data.ecgEnd > ecgBuf.ecgEnd));
    if (ecgBuf && !stale && ecgBuf.ta <= need0 && ecgBuf.tb >= need1) return;
    // Margen para recorrer sin recargar. Acotado a 60 s: con la ventana de 5 min el margen igual a la ventana
    // triplicaba lo que se filtra en cada recarga (y siguiendo lo último se recarga con cada ECG nuevo).
    const pad = Math.min(Math.max(ecgView.win, 10), 60);
    ecgWant = [ecgView.t - pad - 3, ecgView.t + ecgView.win + pad];
    if (!ecgLoading) runEcgLoad();
}
async function runEcgLoad() {
    ecgLoading = true;
    try {
        while (ecgWant) {
            const [a, b] = ecgWant; ecgWant = null;
            ecgBuf = await loadEcgRange(a, b);
            drawEcg();
        }
    } catch (err) {
        console.error('[registro] ECG', err);
    } finally { ecgLoading = false; }
}

// --- navegador de la sesión ---
const NP = { l: 8, r: 8 };
function navX(t, w) { return NP.l + (t - data.t0) / Math.max(1, data.t1 - data.t0) * (w - NP.l - NP.r); }
function drawNav() {
    const { c, w, h } = fit(el.nav);
    if (!data) return;
    const top = 4, bot = h - 16;
    if (data.ecgEnd !== null && data.ecgEnd < data.t1 - 1) {
        const x0 = navX(data.ecgEnd, w);
        c.fillStyle = COL.pending; c.fillRect(x0, top, navX(data.t1, w) - x0, bot - top);
        if (navX(data.t1, w) - x0 > 80) txt(c, 'ECG por copiar', (x0 + navX(data.t1, w)) / 2, (top + bot) / 2 + 4, 'center');
    }
    const mw = Math.max(1, (w - NP.l - NP.r) * 60 / Math.max(1, data.t1 - data.t0));
    data.minutes.forEach((m) => {
        const frac = clamp(m.ecgSec / 60, 0, 1), x = navX(m.minute, w);
        c.fillStyle = m.leadSec > 30 ? COL.leadBar : COL.ecgBar;
        c.fillRect(x, bot - 10 * frac, mw, 10 * frac);
    });
    // FC
    const Y = (v) => top + (1 - (clamp(v, 30, 200) - 30) / 170) * (bot - 14 - top);
    c.strokeStyle = COL.ecg; c.lineWidth = 1.2; c.beginPath();
    let pen = false, last = null;
    data.minutes.forEach((m) => {
        if (m.hrMed == null || (last !== null && m.minute - last > 60)) pen = false;
        if (m.hrMed != null) { const x = navX(m.minute + 30, w), y = Y(m.hrMed); if (pen) c.lineTo(x, y); else c.moveTo(x, y); pen = true; }
        last = m.minute;
    });
    c.stroke();
    // Ciclos y alarmas
    data.cycles.forEach((cy) => { c.fillStyle = COL.nibp; c.fillRect(navX(cy.t0, w), top, Math.max(2, navX(cy.t0 + cy.dur, w) - navX(cy.t0, w)), 4); });
    data.events.filter((e) => e.kind === 1).forEach((e) => { c.fillStyle = COL.alarm; c.fillRect(navX(e.t, w) - 1, top, 2, 8); });
    // Marcas de hora
    const step = niceStep(data.t1 - data.t0, w - NP.l - NP.r, 70);
    for (let t = Math.ceil(data.t0 / step) * step; t <= data.t1; t += step) {
        c.strokeStyle = COL.grid; vline(c, navX(t, w), bot, bot + 3);
        txt(c, step < 60 ? hms(t) : hm(t), navX(t, w), h - 3, 'center');
    }
    // Ventana visible
    if (ecgView.t !== null) {
        const x0 = navX(ecgView.t, w), x1 = Math.max(x0 + 4, navX(ecgView.t + ecgView.win, w));
        c.fillStyle = COL.navWin; c.fillRect(x0 - 2, 1, x1 - x0 + 4, bot);
        c.strokeStyle = COL.selLine; c.lineWidth = 1.5; c.strokeRect(x0 - 2 + 0.5, 1.5, x1 - x0 + 3, bot - 1);
    }
}
dragPan(el.nav, {
    down: (x) => navTo(x), move: (dx, x) => navTo(x), up: () => ensureEcg(), click: (x) => navTo(x),
});
function navTo(clientX) {
    if (!data) return;
    const r = el.nav.getBoundingClientRect();
    const t = data.t0 + (clientX - r.left - NP.l) / Math.max(1, r.width - NP.l - NP.r) * (data.t1 - data.t0);
    setEcgT(t - ecgView.win / 2, false);
}

// --- trazo ---
function drawEcg() {
    const { rows, rowSec } = rowsOf(ecgView.win);
    const wantH = Math.max(180, rows * EP.rowH + 2 * EP.t);
    if (el.ecgWrap && el.ecgWrap.style.height !== wantH + 'px') el.ecgWrap.style.height = wantH + 'px';
    const { c, w, h } = fit(el.ecg);
    if (!data || ecgView.t === null) { txt(c, 'Sin datos de la sesión', w / 2, h / 2, 'center'); el.ecgTime.textContent = ''; return; }
    if (!data.ecgEnd) {
        txt(c, 'El ECG de esta sesión todavía no se copia a este equipo (primero se copian la presión y los eventos).', w / 2, h / 2, 'center');
        el.ecgTime.textContent = '';
        return;
    }
    const pw = Math.max(20, w - EP.l - EP.r), pxs = pw / rowSec, mm = pxs / 25;
    const b = ecgBuf && ecgBuf.session === data.session ? ecgBuf : null;
    const fs = data.fs;
    const gain = ecgView.gain * (EP.rowH * 0.36) / (b ? b.amp : 1);
    const allBeats = [];
    for (let r = 0; r < rows; r++) {
        const ta = ecgView.t + r * rowSec;
        const y0 = EP.t + r * EP.rowH, yMid = y0 + EP.rowH * 0.58;
        const X = (t) => EP.l + (t - ta) * pxs;
        // Cuadrícula. Con zoom de papel (≥ 2,5 px por mm): 1 mm = 40 ms y línea gruesa cada 5 mm (200 ms).
        // Más alejado: líneas de tiempo cada 1/5/10/30/60 s, con la gruesa cada 5 o 6 de ellas.
        c.lineWidth = 1;
        let vMinor, vMajorEvery;
        if (mm >= 2.5) { vMinor = 0.04; vMajorEvery = 5; }
        else if (mm * 5 >= 5) { vMinor = 0.2; vMajorEvery = 5; }
        else { vMinor = [1, 2, 5, 10, 30, 60].find((s) => s * pxs >= 6) || 60; vMajorEvery = vMinor === 2 ? 5 : (vMinor >= 10 ? 6 : 5); }
        const ySp = Math.max(mm, 3);   // cuadros horizontales: los de 1 mm, o de 3 px si el papel quedó muy chico
        for (const major of [false, true]) {
            c.strokeStyle = major ? COL.paper5 : COL.paper1; c.beginPath();
            const k0 = Math.floor(ta / vMinor);
            for (let k = k0; (k * vMinor - ta) * pxs <= pw + 0.5; k++) {
                if (((k % vMajorEvery) === 0) !== major) continue;
                const x = X(k * vMinor);
                if (x < EP.l - 0.5) continue;
                c.moveTo(Math.round(x) + 0.5, y0); c.lineTo(Math.round(x) + 0.5, y0 + EP.rowH);
            }
            for (let n = 0, y = yMid; y >= y0; n++, y -= ySp) if ((n % 5 === 0) === major) { c.moveTo(EP.l, Math.round(y) + 0.5); c.lineTo(EP.l + pw, Math.round(y) + 0.5); }
            for (let n = 1, y = yMid + ySp; y <= y0 + EP.rowH; n++, y += ySp) if ((n % 5 === 0) === major) { c.moveTo(EP.l, Math.round(y) + 0.5); c.lineTo(EP.l + pw, Math.round(y) + 0.5); }
            c.stroke();
        }
        // Horas a lo largo del eje cuando la ventana es larga
        if (rowSec > 10) {
            const st = niceStep(rowSec, pw, 90);
            for (let t = Math.ceil(ta / st) * st; t < ta + rowSec; t += st) {
                if (X(t) - EP.l < 100 || EP.l + pw - X(t) < 30) continue;   // no pisar la hora del comienzo ni salirse
                txt(c, hms(t), X(t), y0 + EP.rowH - 6, 'center', COL.text, MONO);
            }
        }
        if (r > 0) { c.strokeStyle = COL.grid2; hline(c, y0, 0, w); }
        // Zonas sin dato / aún no copiadas / electrodo suelto
        if (b) {
            const i0 = Math.round((ta - b.ta) * fs), i1 = Math.round((ta + rowSec - b.ta) * fs);
            let k = i0;
            while (k < i1) {
                const kind = (k < 0 || k >= b.y.length || !Number.isFinite(b.y[k])) ? 1 : (b.lead[k] ? 2 : 0);
                let j = k + 1;
                while (j < i1 && ((j < 0 || j >= b.y.length || !Number.isFinite(b.y[j])) ? 1 : (b.lead[j] ? 2 : 0)) === kind) j++;
                if (kind) {
                    const xa = X(b.ta + k / fs), xb = X(b.ta + j / fs);
                    c.fillStyle = kind === 1 ? COL.pending : COL.lead; c.fillRect(xa, y0, xb - xa, EP.rowH);
                    if (xb - xa > 120) {
                        const tMid = b.ta + (k + j) / 2 / fs;
                        const msg = kind === 2 ? 'electrodo suelto' : (tMid > data.ecgEnd ? 'aún no copiado' : (b.ta + k / fs < ecgBuf.ta || b.ta + j / fs > ecgBuf.tb ? 'cargando…' : 'sin dato'));
                        txt(c, msg, (xa + xb) / 2, y0 + EP.rowH / 2, 'center', kind === 2 ? COL.warn : COL.text);
                    }
                }
                k = j;
            }
            c.strokeStyle = COL.ecg; c.lineWidth = 1.3; c.lineJoin = 'round';
            drawSeries(c, (k2) => b.y[k2], Math.max(0, i0), Math.min(b.y.length, i1 + 1), (k2) => X(b.ta + k2 / fs),
                (v) => clamp(yMid - v * gain, y0 + 1, y0 + EP.rowH - 1));
            // Latidos y FC latido a latido
            b.beats.forEach((bi, n) => {
                const tb = b.ta + bi / fs;
                if (tb < ta || tb >= ta + rowSec) return;
                allBeats.push(n);
                const x = X(tb);
                if (pxs < 10) return;   // ventanas de varios minutos: los ● se volverían una línea continua
                c.fillStyle = COL.alarm; c.beginPath(); c.arc(x, y0 + 8, pxs >= 20 ? 2.6 : 1.6, 0, 2 * Math.PI); c.fill();
                if (n > 0) {
                    const rr = (bi - b.beats[n - 1]) / fs;
                    if (rr >= 0.25 && rr <= 3 && pxs * rr > 26) txt(c, String(Math.round(60 / rr)), x, y0 + 30, 'center', COL.text, MONO);
                }
            });
            // Latidos del detector del Holter (réplica exacta): ▼ bajo los ●. Naranjo = la réplica y la marca del
            // Holter en la SD no coinciden (no debería pasar; ver test/test_mcu_replica.js).
            if (b.mcu && pxs >= 10) {
                const sz = pxs >= 20 ? 4 : 3;
                b.mcu.list.forEach((mb) => {
                    const tb2 = b.ta + mb.p / fs;
                    if (tb2 < ta || tb2 >= ta + rowSec) return;
                    const x = X(tb2), yT = y0 + 14;
                    c.fillStyle = (mb.st === 'rep' || mb.st === 'hw') ? COL.warn : COL.nibp;
                    c.beginPath(); c.moveTo(x - sz, yT); c.lineTo(x + sz, yT); c.lineTo(x, yT + sz * 1.6); c.closePath(); c.fill();
                });
            }
        } else {
            txt(c, 'cargando…', EP.l + pw / 2, y0 + EP.rowH / 2, 'center');
        }
        // Eventos del tramo
        data.events.filter((e) => (e.kind === 1 || e.kind === 3 || e.kind === 11) && e.t >= ta && e.t < ta + rowSec).forEach((e) => {
            const x = X(e.t + 0.5);
            c.strokeStyle = e.kind === 1 ? COL.alarm : COL.nibp; c.setLineDash([3, 3]); vline(c, x, y0, y0 + EP.rowH); c.setLineDash([]);
            const lbl = e.kind === 1 ? alarmName(e.code) : (e.kind === 3 ? `PANI ${(e.v[1] / 10).toFixed(0)}/${(e.v[2] / 10).toFixed(0)}` : 'inicio PANI');
            txt(c, lbl, x + 4, y0 + EP.rowH - 6, 'left', e.kind === 1 ? COL.alarm : COL.nibp);
        });
        txt(c, hms(ta), EP.l + 4, y0 + EP.rowH - 6 - (data.events.some((e) => e.t >= ta && e.t < ta + 1.5) ? 12 : 0), 'left', COL.textHi, MONO);
    }
    // Barra de 1 s (con ventanas largas las horas del eje ya dan la escala)
    if (rowSec <= 10) {
        c.strokeStyle = COL.textHi; c.lineWidth = 2; hline(c, h - 4, w - EP.r - pxs, w - EP.r);
        txt(c, '1 s', w - EP.r - pxs / 2, h - 8, 'center', COL.textHi);
    }
    // FC de la ventana
    let hr = null;
    if (b) {
        const rr = [];
        const lo = Math.round((ecgView.t - b.ta) * fs), hi = Math.round((ecgView.t + ecgView.win - b.ta) * fs);
        for (let k = 1; k < b.beats.length; k++) if (b.beats[k] >= lo && b.beats[k] < hi) { const v = (b.beats[k] - b.beats[k - 1]) / fs; if (v >= 0.25 && v <= 3) rr.push(v); }
        if (rr.length) hr = Math.round(60 / H.median(rr));
    }
    el.ecgTime.textContent = `${H.fmtTime(Math.floor(ecgView.t), true)} – ${hms(ecgView.t + ecgView.win)} · ` +
        (b ? (hr ? `FC ${hr} lpm en la ventana` : 'sin latidos detectados') : 'cargando…') +
        (b ? mcuCompareText(b, fs) : '') +
        ` · ${MODE_LABEL[b ? b.mode : ecgView.mode]}` +
        (ecgView.follow ? ' · siguiendo lo último copiado' : '');
}

// Comparación en la ventana: latidos del Holter (réplica, ▼) contra los del navegador (●), a ±50 ms; y, con archivos
// v4, si la réplica es idéntica a las marcas del Holter.
function mcuCompareText(b, fs) {
    if (!b.mcu || !b.mcu.any) return '';
    const lo = Math.round((ecgView.t - b.ta) * fs), hi = Math.round((ecgView.t + ecgView.win - b.ta) * fs);
    const mm = b.mcu.list.filter((x) => x.p >= lo && x.p < hi && x.st !== 'hw');
    const bb = b.beats.filter((x) => x >= lo && x < hi);
    const tol = Math.round(0.05 * fs);
    let match = 0, j = 0;
    mm.forEach((x) => {
        while (j < bb.length && bb[j] < x.p - tol) j++;
        if (j < bb.length && Math.abs(bb[j] - x.p) <= tol) { match++; j++; }
    });
    let s = ` · Holter ▼ ${mm.length} / navegador ● ${bb.length}, coinciden ${match}`;
    const bad = b.mcu.list.filter((x) => x.p >= lo && x.p < hi && (x.st === 'rep' || x.st === 'hw')).length;
    if (b.mcu.v4) {
        s += bad ? ` · ⚠ réplica ≠ Holter en ${bad}` : ' · réplica = Holter';
        if (!b.mcu.exact) s += ' (aproximada: el archivo no empieza con la sesión)';
    } else {
        s += ' · réplica aproximada (archivo de un firmware anterior, sin marcas del Holter)';
    }
    return s;
}

// --- interacción con el ECG ---
function ecgPan(dt) { if (ecgView.t !== null) setEcgT(ecgView.t + dt, false); }
dragPan(el.ecg, {
    move: (dx) => {
        const { rowSec } = rowsOf(ecgView.win);
        const r = el.ecg.getBoundingClientRect();
        ecgPan(-dx * rowSec / Math.max(10, r.width - EP.l - EP.r));
    },
    up: () => ensureEcg(),
});
el.ecg.addEventListener('wheel', (ev) => {
    if (ecgView.t === null) return;
    if (ev.shiftKey || Math.abs(ev.deltaX) > Math.abs(ev.deltaY)) {
        ev.preventDefault();
        const r = el.ecg.getBoundingClientRect();
        ecgPan((ev.shiftKey ? ev.deltaY : ev.deltaX) * rowsOf(ecgView.win).rowSec / Math.max(10, r.width));
    }
}, { passive: false });
el.ecg.addEventListener('keydown', (ev) => {
    const k = ev.key, [lo, hi] = ecgLimits();
    if (k === 'ArrowLeft') ecgPan(-ecgView.win);
    else if (k === 'ArrowRight') ecgPan(ecgView.win);
    else if (k === 'PageUp') ecgPan(-60);
    else if (k === 'PageDown') ecgPan(60);
    else if (k === 'Home') setEcgT(lo, false);
    else if (k === 'End') setEcgT(hi, true);
    else return;
    ev.preventDefault();
});
$('ecg-first').addEventListener('click', () => setEcgT(ecgLimits()[0], false));
$('ecg-last').addEventListener('click', () => setEcgT(ecgLimits()[1], true));
$('ecg-back-big').addEventListener('click', () => ecgPan(-60));
$('ecg-fwd-big').addEventListener('click', () => ecgPan(60));
$('hist-ecg-prev').addEventListener('click', () => ecgPan(-ecgView.win));
$('hist-ecg-next').addEventListener('click', () => ecgPan(ecgView.win));
function eventTimes() {
    if (!data) return [];
    const ts = data.events.filter((e) => e.kind === 1).map((e) => e.t);
    data.cycles.forEach((cy) => ts.push(cy.t0));
    return ts.sort((a, b) => a - b);
}
$('ecg-prev-ev').addEventListener('click', () => {
    if (ecgView.t === null) return;
    const c = ecgView.t + ecgView.win / 2 - 1;
    const ts = eventTimes().filter((t) => t < c);
    if (ts.length) setEcgT(ts[ts.length - 1] - ecgView.win / 2, false);
});
$('ecg-next-ev').addEventListener('click', () => {
    if (ecgView.t === null) return;
    const c = ecgView.t + ecgView.win / 2 + 1;
    const t = eventTimes().find((x) => x > c);
    if (t !== undefined) setEcgT(t - ecgView.win / 2, false);
});
el.win.addEventListener('change', () => {
    const center = ecgView.t !== null ? ecgView.t + ecgView.win / 2 : null;
    ecgView.win = Number(el.win.value) || 10;
    if (center !== null) setEcgT(ecgView.follow ? Infinity : center - ecgView.win / 2, ecgView.follow);
});
el.gain.addEventListener('change', () => { ecgView.gain = Number(el.gain.value) || 1; drawEcg(); });
el.mode.value = 'filt';   // el navegador puede restaurar el último valor del formulario: siempre arranca filtrado
el.mode.addEventListener('change', () => {
    ecgView.mode = MODE_HINT[el.mode.value] ? el.mode.value : 'filt';
    el.hint.textContent = MODE_HINT[ecgView.mode];
    ensureEcg();   // vuelve a armar el tramo con el modo nuevo (las tramas ya están en caché)
});
el.goto.addEventListener('change', () => {
    if (!data || !el.goto.value) return;
    const [hh, mi, ss] = el.goto.value.split(':').map(Number);
    const secs = hh * 3600 + mi * 60 + (ss || 0);
    const day0 = Math.floor(data.t0 / 86400) * 86400;
    let best = null;
    for (const d of [day0, day0 + 86400]) {
        const t = d + secs;
        if (t >= data.t0 - 60 && t <= data.t1 + 60 && (best === null || Math.abs(t - data.t0) < Math.abs(best - data.t0))) best = t;
    }
    if (best !== null) goToTime(best);
});

// ============================================================
//  Arrastre genérico (ratón y táctil)
// ============================================================
function dragPan(cv, h) {
    let st = null;
    cv.addEventListener('pointerdown', (ev) => {
        if (ev.button !== undefined && ev.button !== 0) return;
        st = { x: ev.clientX, lastX: ev.clientX, moved: false, id: ev.pointerId };
        try { cv.setPointerCapture && cv.setPointerCapture(ev.pointerId); } catch (_) { /* jsdom */ }
        if (h.down) h.down(ev.clientX);
    });
    cv.addEventListener('pointermove', (ev) => {
        if (!st) return;
        const dx = ev.clientX - st.lastX;
        if (Math.abs(ev.clientX - st.x) > 4) { st.moved = true; cv.classList.add('dragging'); }
        if (st.moved && dx !== 0 && h.move) { st.lastX = ev.clientX; h.move(dx, ev.clientX); }
    });
    const end = (ev) => {
        if (!st) return;
        const s = st; st = null;
        cv.classList.remove('dragging');
        if (!s.moved && h.click) h.click(ev.clientX);
        if (h.up) h.up();
    };
    cv.addEventListener('pointerup', end);
    cv.addEventListener('pointercancel', () => { st = null; cv.classList.remove('dragging'); });
}

// ============================================================
//  Eventos
// ============================================================
let eventsSig = '';
function fillEvents() {
    if (!data) { el.events.innerHTML = ''; eventsSig = ''; return; }
    // 18 = mediciones del build de prueba (3 cada 10 s): no son sucesos para el cuidador y taparían las alarmas.
    const evs = data.events.filter((e) => e.kind !== 10 && e.kind !== 15 && e.kind !== 18).slice(-400).reverse();
    const sig = data.session + ':' + evs.length + ':' + (evs[0] ? evs[0].t + '.' + evs[0].kind : '');
    if (sig === eventsSig) return;
    eventsSig = sig;
    el.events.innerHTML = '';
    evs.forEach((e) => {
        const li = document.createElement('li');
        li.className = e.kind === 1 ? 'ev-alarm' : (e.kind === 8 || e.kind === 7 || e.kind === 6 ? 'ev-fault' : (e.kind === 3 ? 'ev-nibp' : ''));
        const t = document.createElement('span'); t.className = 't'; t.textContent = H.fmtTime(e.t);
        const d = document.createElement('span'); d.textContent = H.describeEvent(e, alarmName);
        li.append(t, d);
        if (data.ecgEnd && e.t <= data.ecgEnd) {
            const b = document.createElement('button');
            b.type = 'button'; b.className = 'btn-secondary btn-small'; b.textContent = 'ECG';
            b.title = 'Ver el ECG de ese momento';
            b.addEventListener('click', () => { goToTime(e.t); el.ecg.scrollIntoView && el.ecg.scrollIntoView({ behavior: 'smooth', block: 'center' }); });
            li.appendChild(b);
        }
        el.events.appendChild(li);
    });
    if (!evs.length) el.events.innerHTML = '<li>Sin eventos copiados todavía</li>';
}

// ============================================================
//  Estado de la copia, carga y refresco
// ============================================================
function updateSync() {
    const e = eng();
    const set = (bar, lbl, pct, text) => { bar.style.width = (pct === null ? 0 : clamp(pct, 0, 100)) + '%'; lbl.textContent = text; };
    if (!e) { el.sync.textContent = 'Almacenamiento local no disponible en este navegador'; return; }
    const st = e.status();
    const live = data && st.holter && st.holter.session === data.session;
    if (!data) { set(el.prsBar, el.prsTxt, null, '--'); set(el.ecgBar, el.ecgTxt, null, '--'); el.sync.textContent = ''; return; }
    if (!live) {
        const done = data.files.every((f) => f.closed);
        set(el.prsBar, el.prsTxt, data.cycles.length ? 100 : 0, `${data.cycles.length} ciclos`);
        set(el.ecgBar, el.ecgTxt, done ? 100 : null, done ? 'completo' : 'parcial');
        el.sync.textContent = done ? 'Sesión terminada: copiada completa a este equipo' : 'Sesión terminada: se muestra lo copiado a este equipo';
        return;
    }
    if (st.prioTotal !== null) {
        set(el.prsBar, el.prsTxt, st.prioTotal ? 100 * st.prioHave / st.prioTotal : 100,
            st.prioMissing === 0 ? 'al día' : `${st.prioHave}/${st.prioTotal}`);
    } else {
        set(el.prsBar, el.prsTxt, st.pct, 'con el ECG');
    }
    set(el.ecgBar, el.ecgTxt, st.pct, st.missing === 0 ? 'al día' : `${st.pct ?? 0} %`);
    el.sync.textContent = st.missing === 0 ? 'Al día con el Holter'
        : `ECG: faltan ~${Math.max(1, st.behindMin)} min de registro` + (st.etaMin !== null ? ` (~${st.etaMin} min)` : '');
}

let rendering = false, renderAgain = false;
async function render() {
    if (rendering) { renderAgain = true; return; }
    rendering = true;
    try {
        do {
            renderAgain = false;
            await renderOnce();
        } while (renderAgain);
    } catch (err) {
        console.error('[registro]', err);
    } finally { rendering = false; }
}
async function renderOnce() {
    if (!eng()) { updateSync(); return; }
    const list = fillSessions();
    if (!list.length) {
        data = null;
        el.empty.textContent = 'Todavía no hay registros copiados a este equipo. Se copian solos mientras haya un monitoreo en curso y esta página esté abierta: primero la presión y los eventos, después el ECG.';
        el.empty.classList.remove('hidden');
        buildLayout(); drawPrs(); drawNav(); drawEcg(); fillEvents(); fillNibp(); updateSync();
        return;
    }
    el.empty.classList.add('hidden');
    const session = Number(el.sess.value || list[0].session);
    const prev = data;
    data = await loadSession(session);
    const changed = !prev || prev.session !== session;
    if (changed) {
        ecgBuf = null; prsView.sel = null; prsView.follow = true; ecgView.follow = true; ecgView.t = null;
        cycCache.clear();
    }
    buildLayout();
    if (prsView.follow) followLast(); else clampPrsView();
    if (ecgView.follow || ecgView.t === null) {
        if (data.ecgEnd) ecgView.t = ecgLimits()[1];
    }
    updateSync();
    drawNav(); drawEcg(); ensureEcg();
    await drawPrs();
    showCycleInfo();
    fillEvents();
    await fillNibp();
}

// Refresco con lo que va llegando: a lo sumo cada 4 s (la presión llega de una vez; el ECG, de a poco).
let lastRender = 0, renderTimer = null;
function requestRender() {
    updateSync();
    if (renderTimer) return;
    const wait = Math.max(0, 4000 - (Date.now() - lastRender));
    renderTimer = setTimeout(() => { renderTimer = null; lastRender = Date.now(); render(); }, wait);
}
window.addEventListener('holter-sync-status', requestRender);
window.addEventListener('holter-theme', () => redrawAll());
window.addEventListener('holter-sync-ready', () => { lastRender = Date.now(); render(); });
setInterval(() => { if (eng()) requestRender(); }, 15000);
el.sess.addEventListener('change', () => { userPickedSession = true; data = null; render(); });

let resizeTimer = null;
const redrawAll = () => { loadColors(); if (!data) return; drawPrs(); drawNav(); drawEcg(); };
if (typeof ResizeObserver !== 'undefined') {
    new ResizeObserver(() => { clearTimeout(resizeTimer); resizeTimer = setTimeout(redrawAll, 60); }).observe(root);
} else {
    window.addEventListener('resize', () => { clearTimeout(resizeTimer); resizeTimer = setTimeout(redrawAll, 60); });
}

$('hist-export-btn').addEventListener('click', async () => {
    if (!data) return;
    for (const f of data.files) {
        const parts = await eng().exportBin(f.key);
        if (!parts) continue;
        const blob = new Blob(parts, { type: 'application/octet-stream' });
        const d = new Date(f.session * 1000);
        const p2 = (v) => String(v).padStart(2, '0');
        const name = `holter_${d.getUTCFullYear()}${p2(d.getUTCMonth() + 1)}${p2(d.getUTCDate())}_` +
                     `${p2(d.getUTCHours())}${p2(d.getUTCMinutes())}_f${f.file}.BIN`;
        const a = document.createElement('a');
        a.href = URL.createObjectURL(blob);
        a.download = name;
        document.body.appendChild(a); a.click(); a.remove();
        setTimeout(() => URL.revokeObjectURL(a.href), 10000);
    }
});

$('hist-delete-btn').addEventListener('click', async () => {
    if (!data) return;
    if (!window.confirm('¿Borrar esta sesión de este equipo? La tarjeta SD del Holter no se modifica.')) return;
    for (const f of data.files) { await eng().deleteFile(f.key); anchors.delete(f.key); fileCache.delete(f.key); }
    data = null; ecgBuf = null; frameCache.clear(); cycCache.clear(); tableSig = ''; eventsSig = '';
    userPickedSession = false;
    render();
});

// Para las pruebas y la consola.
window.holterRecord = { render, state: () => ({ data, prsView, ecgView, layout, ecgBuf }), goToTime, selectCycle, setEcgT };

if (eng()) render();
}());
