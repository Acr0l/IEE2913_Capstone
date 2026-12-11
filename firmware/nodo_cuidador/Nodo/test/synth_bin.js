// Archivo .BIN sintético con el MISMO formato del Holter (sd_format.h), para las pruebas del histórico:
// encabezado v3, 130 s de ECG a 250 Hz con FC conocida (72 lpm el primer minuto, 96 después), un ciclo de
// presión con envolvente conocida a los 70 s y una trama de eventos (resultado NIBP y alarma 0x12).
const path = require('path');
const H = require(path.resolve(__dirname, '../data/holter_db.js'));

// ---- Constructores de tramas (espejo de sd_format.c) ----
const w16 = (u8, o, v) => { u8[o] = v & 255; u8[o + 1] = (v >> 8) & 255; };
const w32 = (u8, o, v) => { w16(u8, o, v & 0xFFFF); w16(u8, o + 2, (v >>> 16) & 0xFFFF); };
function finish(f, type, flags, t, idx) {
    f[0] = 0xA5; f[1] = (type << 4) | flags; w32(f, 2, t); w32(f, 6, idx);
    w16(f, 510, H.crc16(f, 510));
    return f;
}
const T0 = Math.floor(Date.UTC(2026, 9, 25, 21, 0, 0) / 1000);   // hora local "ingenua"
function header() {
    const f = new Uint8Array(512), p = 10;
    'HOLTER'.split('').forEach((c, i) => { f[p + i] = c.charCodeAt(0); });
    f[p + 6] = 3; w32(f, p + 16, T0); w32(f, p + 20, T0); f[p + 24] = 1; w16(f, p + 26, 250); f[p + 28] = 14;
    w32(f, p + 30, 219726); w16(f, p + 34, 250); f[p + 48] = 2; f[p + 49] = 1; w16(f, p + 56, 50);
    f[p + 58] = 0; w32(f, p + 60, 19080); w32(f, p + 64, 83333); w16(f, p + 68, 5430); w16(f, p + 70, 2651);
    return finish(f, 1, 0, T0, 0);
}
let seed = 7;
const rnd = () => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff; };
const gauss = () => Math.sqrt(-2 * Math.log(rnd() + 1e-9)) * Math.cos(2 * Math.PI * rnd());
function ecgCode(i) {
    const t = i / 250, hr = t < 60 ? 72 : 96, period = 60 / hr;
    const ph = t < 60 ? t % period : (t - 60) % period;
    const g = (c, s, a) => a * Math.exp(-0.5 * ((ph - c) / s) ** 2);
    const v = 7000 + g(0.20, 0.010, 900) - g(0.18, 0.008, 120) - g(0.225, 0.008, 150) + g(0.45, 0.04, 180) +
              g(0.08, 0.02, 60) + 60 * Math.sin(2 * Math.PI * 0.25 * t) + 6 * gauss();
    return Math.max(0, Math.min(16383, Math.round(v)));
}
function ecgFrame(k) {
    const f = new Uint8Array(512);
    for (let i = 0; i < 250; i++) w16(f, 10 + 2 * i, ecgCode(250 * k + i));
    return finish(f, 2, 0, T0 + k, 250 * k);
}
// Ciclo de presión a 50 Hz: 1 s de cero, inflado a 180 mmHg, retención, desinflado a 3 mmHg/s hasta 40.
const MAP = 93, W_HI = 32, W_LO = 26, HRP = 1.2;
function pressureSeries() {
    const mvPerCode = 0.219726, zeroMv = 190.8, k = 8.3333, dc = [], ac = [];
    let p = 0;
    const push = (pp, osc) => { dc.push(Math.round((zeroMv + pp * k) / mvPerCode + 2 * gauss())); ac.push(Math.round(5898 + osc + 3 * gauss())); };
    for (let i = 0; i < 50; i++) push(0, 0);
    while (p < 180) { p += 20 / 50; push(p, 0); }
    for (let i = 0; i < 75; i++) push(p, 0);
    let t = 0;
    while (p > 38) {
        p -= 3.0 / 50; t += 1 / 50;
        const w = p > MAP ? W_HI : W_LO;
        const a = 400 * Math.exp(-(((p - MAP) / w) ** 2));
        push(p, a * Math.sin(2 * Math.PI * HRP * t));
    }
    return { dc, ac };
}
function pressureFrames(series, idx0, t0) {
    const out = [];
    for (let a = 0; a < series.dc.length; a += 120) {
        const n = Math.min(120, series.dc.length - a), f = new Uint8Array(512);
        w16(f, 10, n);
        for (let i = 0; i < n; i++) { w16(f, 12 + 4 * i, series.dc[a + i]); w16(f, 14 + 4 * i, series.ac[a + i]); }
        out.push(finish(f, 3, 0, t0 + Math.floor(a / 50), idx0 + 5 * a));
    }
    return out;
}
function eventsFrame(evs, t) {
    const f = new Uint8Array(512);
    f[10] = evs.length;
    evs.forEach((e, i) => { const r = 11 + 12 * i; w32(f, r, e.t); f[r + 4] = e.kind; f[r + 5] = e.code;
        e.v.forEach((v, j) => w16(f, r + 6 + 2 * j, v & 0xFFFF)); });
    return finish(f, 4, 0, t, 0);
}

// Archivo: encabezado, 130 s de ECG, un ciclo de presión intercalado a los 70 s, eventos.
const frames = [header()];
const series = pressureSeries();
for (let k = 0; k < 130; k++) {
    frames.push(ecgFrame(k));
    if (k === 70) frames.push(...pressureFrames(series, 250 * 70, T0 + 70));
    if (k === 110) frames.push(eventsFrame([{ t: T0 + 110, kind: 3, code: 0, v: [930, 1220, 760] },
                                            { t: T0 + 111, kind: 1, code: 0x12, v: [0, 0, 0] }], T0 + 110));
}


module.exports = { frames, T0, series, MAP, W_HI, W_LO, w32 };
