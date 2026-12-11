// Réplica del detector de onda R del Holter en el navegador (data/holter_db.js, McuEcgReplica) contra el
// firmware REAL: fixtures/mcu_ecg_golden.* los genera MCU/tests/test_ecg_golden.c (make -C tests golden) con
// ecg_analysis.c compilado en el PC sin FMA, igual que en el MCU.
//   node test/test_mcu_replica.js
// Exige que, a partir de las muestras de la SD (código + electrodo suelto por muestra), la réplica informe
// EXACTAMENTE los mismos latidos, en la misma muestra, con la misma FC publicada, y que coincidan con las
// marcas de latido que el firmware deja en la SD (bit 14).
const fs = require('fs');
const path = require('path');
const H = require(path.resolve(__dirname, '../data/holter_db.js'));

let fails = 0;
const check = (c, m) => { if (!c) { console.log('  FALLA: ' + m); fails++; } else console.log('  ok: ' + m); };

const dir = path.join(__dirname, 'fixtures');
const g = JSON.parse(fs.readFileSync(path.join(dir, 'mcu_ecg_golden.json'), 'utf8'));
const bin = fs.readFileSync(path.join(dir, 'mcu_ecg_golden.bin'));
const sd = new Uint16Array(g.samples);
for (let i = 0; i < g.samples; i++) sd[i] = bin[2 * i] | (bin[2 * i + 1] << 8);

console.log('- constantes de la réplica = las del firmware (app_config.h)');
const f32 = Math.fround;
const diff = Object.keys(g.consts).filter((k) => {
    const v = g.consts[k], r = H.MCU_ECG[k];
    return typeof r !== 'number' || (Number.isInteger(v) ? r !== v : f32(r) !== f32(v));
});
check(diff.length === 0, 'MCU_ECG coincide con el firmware' + (diff.length ? ' (distintas: ' + diff.join(', ') + ')' : ''));
check(g.fs === H.MCU_ECG.FS, 'frecuencia de muestreo');

console.log('- réplica sobre las muestras de la SD');
const t0 = Date.now();
const rep = new H.McuEcgReplica();
const beats = [], marks = [];
let inGap = false;
for (let i = 0; i < g.samples; i++) {
    const v = sd[i];
    if (v === H.NO_DATA) { if (!inGap) rep.gap(); inGap = true; continue; }
    inGap = false;
    if (v & H.ECG_RMARK) marks.push(i);
    const r = rep.push(v & H.ECG_CODE_MASK, (v & H.ECG_LEADOFF) !== 0);
    if (r) beats.push([i, r.hr]);
}
const ms = Date.now() - t0;
console.log(`  ${g.samples} muestras (${g.samples / g.fs / 60} min) en ${ms} ms; firmware ${g.beats.length} latidos,` +
            ` réplica ${beats.length}; ${g.drops} buffers perdidos, ${g.lead_samples} muestras con electrodo suelto`);
let firstBad = -1;
for (let k = 0; k < Math.max(beats.length, g.beats.length); k++) {
    const a = beats[k], b = g.beats[k];
    if (!a || !b || a[0] !== b[0] || a[1] !== b[1]) { firstBad = k; break; }
}
check(firstBad < 0, 'mismos latidos, en la misma muestra y con la misma FC que el firmware' +
      (firstBad >= 0 ? ` (primera diferencia en el latido ${firstBad}: réplica ${JSON.stringify(beats[firstBad])},` +
                       ` firmware ${JSON.stringify(g.beats[firstBad])})` : ''));
check(marks.length === g.beats.length && marks.every((m, k) => m === g.beats[k][0]),
      'las marcas de latido de la SD (bit 14) son los latidos del firmware');
check(g.beats.length > 600 && g.drops > 0 && g.lead_samples > 0, 'el vector cubre latidos, buffers perdidos y electrodo suelto');
check(ms < 3000, 'rápida: 10 min de ECG en < 3 s');

console.log('- posición de la R a partir del aviso del latido');
// El latido se informa al cerrar la ventana de pico; el dashboard ubica la R buscando el máximo del ECG
// alrededor de aviso - MCU_R_OFFSET. Aquí se comprueba que ese centro cae cerca de la R verdadera.
const trueR = g.true_r;
const err = [];
let j = 0;
beats.forEach(([d]) => {
    const c = d - H.MCU_R_OFFSET;
    while (j + 1 < trueR.length && Math.abs(trueR[j + 1] - c) <= Math.abs(trueR[j] - c)) j++;
    err.push(c - trueR[j]);
});
err.sort((a, b) => a - b);
const p05 = err[Math.floor(err.length * 0.05)], p95 = err[Math.floor(err.length * 0.95)], med = err[err.length >> 1];
console.log(`  aviso - ${H.MCU_R_OFFSET} - R verdadera: mediana ${med}, p5 ${p05}, p95 ${p95} muestras`);
check(Math.abs(med) <= 3 && p05 >= -15 && p95 <= 15, 'el centro de búsqueda queda a ±60 ms de la R en el 90 % de los latidos');

console.log('- camino del dashboard: tramas de la SD -> FileProcessor (incremental, con recarga a mitad)');
{
    const w16 = (u8, o, v) => { u8[o] = v & 255; u8[o + 1] = (v >> 8) & 255; };
    const w32 = (u8, o, v) => { w16(u8, o, v & 0xFFFF); w16(u8, o + 2, (v >>> 16) & 0xFFFF); };
    const finish = (f, type, flags, t, idx) => { f[0] = 0xA5; f[1] = (type << 4) | flags; w32(f, 2, t); w32(f, 6, idx); w16(f, 510, H.crc16(f, 510)); return f; };
    const T0 = Math.floor(Date.UTC(2026, 9, 28, 10, 0, 0) / 1000);
    const hdr = new Uint8Array(512);
    'HOLTER'.split('').forEach((c, i) => { hdr[10 + i] = c.charCodeAt(0); });
    hdr[16] = 4; w32(hdr, 26, T0); w32(hdr, 30, T0); hdr[34] = 1; w16(hdr, 36, 250); hdr[38] = 14;
    const frames = [finish(hdr, 1, 0, T0, 0)];
    for (let k = 0; k * 250 < g.samples; k++) {
        const f = new Uint8Array(512);
        let any = false;
        for (let i = 0; i < 250; i++) { const v = sd[250 * k + i]; w16(f, 10 + 2 * i, v); if (v !== H.NO_DATA) any = true; }
        if (any) frames.push(finish(f, 2, 0, T0 + k, 250 * k));   // un buffer perdido entero deja la trama sin dato
    }
    check(H.parseHeader(frames[0]).version === 4, 'encabezado v4');
    const collect = (mins) => { const b = []; mins.forEach((m) => m.mcu.b.forEach((d, i) => b.push([d, m.mcu.hr[i]]))); return b; };
    const run = (reloadAt) => {
        let p = new H.FileProcessor(null), done = [], state = null, ckpt = 0;
        for (let n = 0; n < frames.length; n++) {
            if (reloadAt !== null && n === reloadAt) {
                // Recarga de la página: se descarta lo que no llegó a un minuto completo y se retoma desde el
                // último punto de control con el estado guardado (como SyncEngine._process).
                p = new H.FileProcessor(H.parseHeader(frames[0]));
                if (state && state.at === ckpt) p.repRestore(state);
                n = ckpt; reloadAt = null;
            }
            const r = p.processFrame(n, frames[n]);
            done.push(...r.minutes);
            if (r.checkpoint !== null) { ckpt = r.checkpoint; state = r.repState; }
        }
        const part = p.partial();
        if (part) done.push(part);
        return { beats: collect(done), exact: done.every((m) => m.mcu.exact), marks: done.reduce((a, m) => a + m.mcu.k.length, 0) };
    };
    const a = run(null), b = run(Math.floor(frames.length * 0.55));
    const same = (x) => x.length === g.beats.length && x.every((v, k) => v[0] === g.beats[k][0] && v[1] === g.beats[k][1]);
    check(same(a.beats) && a.exact, 'FileProcessor: mismos latidos y FC que el firmware, marcada como exacta');
    check(same(b.beats), 'tras recargar a mitad (estado guardado en el punto de control) sigue siendo idéntica');
    check(a.marks === g.beats.length, 'el procesador recoge las marcas del Holter (bit 14) para compararlas');
}

console.log(fails ? `réplica del MCU: ${fails} FALLA(S)` : 'réplica del MCU: OK');
process.exit(fails ? 1 : 0);
