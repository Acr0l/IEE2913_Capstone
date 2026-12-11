// ============================================================
//  holter_db.js — Histórico de la SD del Holter en el navegador del cuidador.
//
//  Qué hace (SINCRONIZACION_HISTORICO.md en la carpeta MCU):
//   1) Formato de la SD (sd_format.h del Holter): CRC, tramas, encabezado,
//      ECG crudo, presión DC/AC, eventos y cierre. Mismo lector que
//      python/read_holter.py, en JavaScript.
//   2) Procesamiento local de los datos CRUDOS: filtrado del ECG, detección de
//      latidos (Pan-Tompkins), FC por minuto y estimación oscilométrica de
//      cada ciclo de presión (mismo método que el Holter). Las mediciones del
//      Holter (eventos NIBP, alarmas) se muestran junto a las locales.
//   3) Almacén local en IndexedDB: las tramas de 512 B tal cual (se pueden
//      exportar como .BIN idéntico al de la tarjeta) y lo que se calcula de
//      ellas (resumen por minuto, eventos, ciclos de presión).
//   4) SyncEngine: decide desde qué trama le falta el histórico y se lo pide al
//      Nodo (POST /api/sync); recibe las tramas por el WebSocket (mensajes
//      binarios) y las guarda. Prioridad baja de punta a punta: el Holter solo
//      lee la SD con la grabación al día y el Nodo solo envía con la cola libre.
//
//  Se usa en el navegador (window.HolterDB) y en las pruebas de Node
//  (module.exports). No depende de ninguna biblioteca.
// ============================================================
(function (root, factory) {
    if (typeof module === 'object' && module.exports) module.exports = factory();
    else root.HolterDB = factory();
}(typeof self !== 'undefined' ? self : this, function () {
'use strict';

// ------------------------------------------------------------
//  1) Formato de la SD (sd_format.h)
// ------------------------------------------------------------
const FRAME = 512;
const HDR = 10;               // sync, tipo|banderas, t u32, idx u32
const T = { HEADER: 1, ECG: 2, PRS: 3, EVT: 4, CLOSE: 5, IMU: 6 };
const NO_DATA = 0xFFFF;
const ECG_PER_FRAME = 250;
const FLAG = { SETTLING: 1, TIME_INVALID: 2, GAP: 4, LEADOFF: 8 };

// Mensaje binario del Nodo (src/sd_sync.h): 'S' | versión | session u32 | file u8 | trama u32 | rango u32 | 512 B.
// rango = posición en el índice prioritario del Holter (presión, eventos) o RANK_NONE (tramas en orden).
const WS_MAGIC = 0x53, WS_VERSION = 2, WS_HDR = 15;
const RANK_NONE = 0xFFFFFFFF;

function crc16(u8, n) {
    let crc = 0xFFFF;
    for (let i = 0; i < n; i++) {
        crc ^= u8[i] << 8;
        for (let b = 0; b < 8; b++) crc = (crc & 0x8000) ? ((crc << 1) ^ 0x1021) & 0xFFFF : (crc << 1) & 0xFFFF;
    }
    return crc;
}

function frameOk(u8) {
    return u8.length >= FRAME && u8[0] === 0xA5 && (u8[510] | (u8[511] << 8)) === crc16(u8, 510);
}

const rd16 = (u8, o) => u8[o] | (u8[o + 1] << 8);
const rd32 = (u8, o) => (u8[o] | (u8[o + 1] << 8) | (u8[o + 2] << 16) | (u8[o + 3] << 24)) >>> 0;
const rdi16 = (u8, o) => { const v = rd16(u8, o); return v >= 0x8000 ? v - 0x10000 : v; };

function frameInfo(u8) {
    return { type: u8[1] >> 4, flags: u8[1] & 15, t: rd32(u8, 2), idx: rd32(u8, 6) };
}

function parseHeader(u8) {
    const p = HDR;
    const h = {
        magic: String.fromCharCode(...u8.subarray(p, p + 6)),
        version: u8[p + 6],
        sessionId: rd32(u8, p + 16),
        startEpoch: rd32(u8, p + 20),
        timeSource: u8[p + 24],
        fsHz: rd16(u8, p + 26),
        adcBits: u8[p + 28],
        uvPerCode: rd32(u8, p + 30) / 1000,
        thr: [0, 1, 2, 3, 4, 5].map((i) => rd16(u8, p + 36 + 2 * i)),
        fw: [u8[p + 48], u8[p + 49], u8[p + 50]],
        batteryPct: u8[p + 51],
        prsFsHz: rd16(u8, p + 56) || 50,
        // Calibración de presión (v3); valores de la recta medida si el archivo es v2.
        fileSeq: 0, prsZeroMv: 190.8, prsMvPerMmhg: 8.3333, prsAcGain: 54.3, prsHwCutMmhg: NaN,
    };
    if (h.version >= 3) {
        h.fileSeq = u8[p + 58];
        h.prsZeroMv = rd32(u8, p + 60) / 100;
        h.prsMvPerMmhg = rd32(u8, p + 64) / 10000;
        h.prsAcGain = rd16(u8, p + 68) / 100;
        h.prsHwCutMmhg = rd16(u8, p + 70) / 10;
    }
    return h;
}

function parseEvents(u8) {
    const n = Math.min(u8[HDR], 41);
    const out = [];
    for (let i = 0; i < n; i++) {
        const r = HDR + 1 + i * 12;
        out.push({ t: rd32(u8, r), kind: u8[r + 4], code: u8[r + 5],
                   v: [rdi16(u8, r + 6), rdi16(u8, r + 8), rdi16(u8, r + 10)] });
    }
    return out;
}

// Muestra de ECG en la SD (sd_format.h, versión 4): bits 13..0 código ADC, bit 14 latido informado por el
// detector del Holter en esa muestra, bit 15 electrodo suelto en esa muestra. 0xFFFF = sin dato.
const ECG_CODE_MASK = 0x3FFF, ECG_RMARK = 0x4000, ECG_LEADOFF = 0x8000;

// Solo los códigos ADC (NO_DATA se conserva). Con archivos v3 los bits 14-15 vienen en 0.
function ecgSamples(u8) {
    const s = new Array(ECG_PER_FRAME);
    for (let i = 0; i < ECG_PER_FRAME; i++) {
        const v = rd16(u8, HDR + 2 * i);
        s[i] = v === NO_DATA ? NO_DATA : (v & ECG_CODE_MASK);
    }
    return s;
}

// Muestras con sus marcas por muestra: { code, lead, rmark } (Uint16Array / Uint8Array de 250).
function ecgSamplesMarked(u8) {
    const code = new Uint16Array(ECG_PER_FRAME), lead = new Uint8Array(ECG_PER_FRAME), rmark = new Uint8Array(ECG_PER_FRAME);
    for (let i = 0; i < ECG_PER_FRAME; i++) {
        const v = rd16(u8, HDR + 2 * i);
        if (v === NO_DATA) { code[i] = NO_DATA; continue; }
        code[i] = v & ECG_CODE_MASK;
        lead[i] = (v & ECG_LEADOFF) ? 1 : 0;
        rmark[i] = (v & ECG_RMARK) ? 1 : 0;
    }
    return { code, lead, rmark };
}

function prsSamples(u8) {
    const n = Math.min(rd16(u8, HDR), 124);
    const dc = new Array(n), ac = new Array(n);
    for (let i = 0; i < n; i++) { dc[i] = rd16(u8, HDR + 2 + 4 * i); ac[i] = rd16(u8, HDR + 4 + 4 * i); }
    return { n, dc, ac };
}

function parseClose(u8) {
    const p = HDR;
    return { endEpoch: rd32(u8, p), reason: u8[p + 4], totalSamples: rd32(u8, p + 8), frames: rd32(u8, p + 12),
             prsValidDay: rd16(u8, p + 28), prsTotalDay: rd16(u8, p + 30),
             prsValidNight: rd16(u8, p + 32), prsTotalNight: rd16(u8, p + 34) };
}

// Hora: el Holter guarda la hora LOCAL como si fuera UTC (epoch "ingenuo").
function fmtTime(t, withDate) {
    const d = new Date(t * 1000);
    const p2 = (x) => String(x).padStart(2, '0');
    const hm = `${p2(d.getUTCHours())}:${p2(d.getUTCMinutes())}:${p2(d.getUTCSeconds())}`;
    return withDate ? `${p2(d.getUTCDate())}-${p2(d.getUTCMonth() + 1)}-${d.getUTCFullYear()} ${hm}` : hm;
}

// Catálogo de eventos (sd_format.h); mismos textos que python/read_holter.py.
const EVT_KIND = { 1: 'Alarma', 2: 'ACK', 3: 'Presión', 5: 'Reinicio', 6: 'Presión inválida', 7: 'Ciclo abortado',
    8: 'Falla', 9: 'Sensor', 10: 'Métricas', 11: 'Inicio de ciclo', 12: 'Fin de ciclo', 13: 'Ciclo omitido',
    14: 'Batería', 15: 'Estado', 16: 'SD', 17: 'Sesión', 18: 'Prueba' };
const EST_STATUS = { 1: 'pocos latidos', 2: 'sin máximo', 3: 'pocos puntos antes del máximo',
    4: 'pocos puntos después del máximo', 5: 'sin cruce de PAS', 6: 'sin cruce de PAD', 7: 'orden PAD<PAM<PAS',
    8: 'presión de pulso fuera de rango' };
// El Holter actual solo informa la 5 (y recién al terminar el ciclo); las demás aparecen en registros anteriores.
const FAULTS = { 1: 'cero del sensor', 2: 'sensor congelado', 3: 'sensor saturado', 4: 'saltos del sensor',
    5: 'la presión no subió (sistema de actuación)', 6: 'fuga', 7: 'válvula no libera', 8: 'válvula no regula' };
// El Holter actual solo corta un ciclo por 1, 2, 3 o 6; los demás motivos aparecen en registros anteriores.
const ABORT = { 1: 'presión máxima (software)', 2: 'presión máxima (hardware)', 3: 'manga > 180 s', 4: 'bomba',
    5: 'válvula (sellar)', 6: 'sin muestras del ADC', 7: 'sensor', 8: 'fuga', 9: 'válvula no libera',
    10: 'válvula no regula' };
const PHASE = { 0: '-', 1: 'auto-cero', 2: 'inflado', 3: 'retención', 4: 'desinflado', 5: 'vaciado' };
const OUTCOME = { 0: 'omitido', 1: 'abortado', 2: 'inválido', 3: 'válido' };
const SKIP = { 1: 'estado', 2: 'lectura de batería', 3: 'batería sin dato reciente', 4: 'batería baja',
    5: 'cambio de estado', 6: 'ADC' };
const SD_EVT = { 1: 'error', 2: 'reabierta', 3: 'recuperada', 4: 'poco espacio' };
const SD_STAGE = { 0: 'escritura', 1: 'init de la tarjeta', 2: 'montaje FAT', 3: 'nombre', 4: 'apertura', 5: 'encabezado' };
// Causa de un reinicio del Holter (MCU/reset_diag.h): Slow_Telemetry[34-35] y evento «sesión interrumpida».
const RESET_KIND = { 1: 'corte de alimentación (revisar cable, conector y batería)', 2: 'botón RESET', 3: 'watchdog',
    4: 'error fatal del firmware', 5: 'bloqueo de la CPU', 6: 'reinicio por software', 7: 'otro' };
const RESET_FATAL = { 0: 'excepción de CPU', 1: 'IRQ espuria', 2: 'desborde de pila', 3: 'k_oops', 4: 'assert' };
const RESET_THREAD = { 0: 'hilo desconocido', 1: 'hilo ECG', 2: 'hilo de presión', 3: 'hilo SD', 4: 'envío BLE',
    5: 'pila BLE / sistema', 6: 'otro hilo', 7: 'main / idle' };
// Texto de la causa; '' si no se conoce (firmware anterior del Holter: 0).
function resetCauseText(kind, detail) {
    const d = detail | 0;
    if (kind === 3) {
        const who = [[1, 'ECG'], [2, 'presión'], [4, 'SD']].filter(([b]) => d & b).map(([, n]) => n);
        return 'watchdog: ' + (who.length ? `${who.join(', ')} sin actividad` : 'sin hilo identificado');
    }
    if (kind === 4) return `error fatal: ${RESET_FATAL[d >> 3] || 'razón ' + (d >> 3)} en ${RESET_THREAD[d & 7]}`;
    return RESET_KIND[kind] || '';
}

// Último intento de medición de presión (Slow_Telemetry[36-37], NIBP_RES_* del Holter) en palabras para el
// cuidador. null si fue válida o no hay dato.
const NIBP_SKIP_TEXT = { 1: 'el Holter no estaba midiendo', 2: 'no se pudo leer la batería',
    3: 'sin lectura reciente de la batería', 4: 'batería baja', 5: 'el estado del Holter cambió', 6: 'falla del conversor de presión' };
function nibpResultText(result, reason) {
    if (result === 2) return `inválida (${EST_STATUS[reason] || 'la señal no permitió calcularla'})`;
    if (result === 3) return `abortada (${ABORT[reason] || 'falla'})`;
    if (result === 4) return `no realizada (${NIBP_SKIP_TEXT[reason] || 'condición del equipo'})`;
    // El ciclo se completó, pero la presión no subió (como con la válvula abierta): alarma 0x14 del Holter.
    if (result === 5) return 'falla del sistema de actuación: la presión de la manga no subió (revisar válvula, bomba y manga)';
    return null;
}

const NAN16 = -32768;
const x = (v, k) => (v === NAN16 ? '--' : (v / k).toFixed(k === 100 ? 2 : 1));

function describeEvent(e, alarmName) {
    const [a, b, c] = e.v;
    const an = (code) => (alarmName ? alarmName(code) : `0x${code.toString(16).padStart(2, '0').toUpperCase()}`);
    switch (e.kind) {
    case 1: return `Alarma: ${an(e.code)}`;
    case 2: return `Confirmada: ${an(e.code)}`;
    case 3: return `PAM/PAS/PAD = ${x(a, 10)} / ${x(b, 10)} / ${x(c, 10)} mmHg`;
    case 5: return 'Reinicio por error de SD';
    case 6: return `Lectura inválida: ${EST_STATUS[e.code] || e.code}`;
    case 7: return `Abortado (${ABORT[e.code] || e.code}) en ${PHASE[a] || a}, ${x(b, 10)} mmHg`;
    case 8: return `Falla: ${FAULTS[e.code] || e.code}`;
    case 9: return e.code === 0 ? `Cero del sensor ${x(a, 100)} mmHg` : `Sensor: ${FAULTS[e.code] || e.code}`;
    case 10: return e.code === 0 ? `Inflado ${x(a, 100)} mmHg/s, fuga ${x(b, 100)} mmHg/s`
                                 : `Desinflado ${x(a, 100)} mmHg/s, pack ${x(c, 100)} V`;
    case 11: return `Inicio de ciclo: objetivo ${x(a, 10)} mmHg`;
    case 12: return `Fin de ciclo (${OUTCOME[e.code] || e.code}), ${x(a, 10)} s, ${x(b, 100)} mmHg/s`;
    case 13: return `Ciclo omitido: ${SKIP[e.code] || e.code}`;
    case 14: return `Batería ${x(a, 100)} V (${b} %)`;
    case 15: return `Estado ${a} → ${e.code}`;
    case 16: return e.code === 1 && (a || b || c) ? `SD: error (${SD_STAGE[a] || a}, rc ${b}, ${c} intentos)`
                                                  : `SD: ${SD_EVT[e.code] || e.code}`;
    case 17: {
        if (e.code !== 1) return `Sesión (${e.code})`;
        const why = resetCauseText(a, b);
        return 'La sesión anterior fue interrumpida' + (why ? ` (${why})` : '');
    }
    case 18:   // solo el build de prueba del Holter (test_instr.c): cada 10 s
        return e.code === 0 ? `Prueba: escritura SD máx ${x(a, 10)} ms (${c} tramas)`
             : e.code === 1 ? `Prueba: RAM ocupada ${a * 16} B, menor pila libre ${c} B`
             : e.code === 2 ? `Prueba: build de prueba (presión cada ${a} s)` : `Prueba (${e.code})`;
    default: return `${EVT_KIND[e.kind] || e.kind} ${e.code}`;
    }
}

// ------------------------------------------------------------
//  2) Procesamiento de señales
// ------------------------------------------------------------

// Biquad RBJ (forma directa II transpuesta).
class Biquad {
    constructor(b0, b1, b2, a1, a2) { Object.assign(this, { b0, b1, b2, a1, a2 }); this.z1 = 0; this.z2 = 0; }
    step(xv) {
        const y = this.b0 * xv + this.z1;
        this.z1 = this.b1 * xv - this.a1 * y + this.z2;
        this.z2 = this.b2 * xv - this.a2 * y;
        return y;
    }
    // Estado de régimen para una entrada constante xv (sin transitorio de arranque).
    prime(xv) {
        const g = (this.b0 + this.b1 + this.b2) / (1 + this.a1 + this.a2);
        const y = g * xv;
        this.z1 = y - this.b0 * xv;
        this.z2 = this.b2 * xv - this.a2 * y;
    }
    static design(kind, f0, fs, q) {
        const w = 2 * Math.PI * f0 / fs, c = Math.cos(w), al = Math.sin(w) / (2 * q);
        let b0, b1, b2;
        if (kind === 'lp') { b0 = (1 - c) / 2; b1 = 1 - c; b2 = (1 - c) / 2; }
        else if (kind === 'hp') { b0 = (1 + c) / 2; b1 = -(1 + c); b2 = (1 + c) / 2; }
        else if (kind === 'bp') { b0 = al; b1 = 0; b2 = -al; }
        else { b0 = 1; b1 = -2 * c; b2 = 1; }   // notch
        const a0 = 1 + al;
        return new Biquad(b0 / a0, b1 / a0, b2 / a0, (-2 * c) / a0, (1 - al) / a0);
    }
}

const BUTTER_Q = Math.SQRT1_2;

// Cadena de visualización del ECG: 0,5–40 Hz y, salvo notch = false, el notch de 50 Hz de la red.
function ecgDisplayChain(fs, notch) {
    const ch = [Biquad.design('hp', 0.5, fs, BUTTER_Q), Biquad.design('lp', 40, fs, BUTTER_Q)];
    if (notch !== false) ch.push(Biquad.design('notch', 50, fs, 4));
    return ch;
}

// Filtrado de fase cero (ida y vuelta) de un arreglo: la forma de onda no se desplaza. Devuelve un Float64Array.
// Bucles sobre arreglos tipados (sin map/reduce ni copias invertidas): el visor del registro filtra tramos de varios
// minutos cada vez que llega ECG nuevo, y esto corre en el hilo principal del navegador.
function filtfilt(chainFactory, xs) {
    const n = xs.length;
    const out = new Float64Array(n);
    if (n === 0) return out;
    const fwd = new Float64Array(n);
    const run = (src, dst, reverse) => {
        const ch = chainFactory();
        const nb = ch.length;
        const first = reverse ? src[n - 1] : src[0];
        for (let j = 0; j < nb; j++) ch[j].prime(first);
        for (let k = 0; k < n; k++) {
            const i = reverse ? n - 1 - k : k;
            let v = src[i];
            for (let j = 0; j < nb; j++) v = ch[j].step(v);
            dst[i] = v;
        }
    };
    run(xs, fwd, false);
    run(fwd, out, true);
    return out;
}

// Detector de QRS tipo Pan-Tompkins (1985), en flujo:
//   pasa-banda 5-15 Hz -> derivada de 5 puntos -> cuadrado -> integración de 150 ms ->
//   picos con umbrales adaptativos de señal y ruido, período refractario de 200 ms,
//   búsqueda hacia atrás (searchback) con medio umbral si pasan 1,66 x RR medio sin latido y
//   descarte de ondas T (pendiente < 1/2 de la del QRS anterior a menos de 360 ms).
// push(x) devuelve el índice (en muestras desde reset) de cada R detectada, con unos 200 ms de retardo.
class QrsDetector {
    constructor(fs) {
        this.fs = fs;
        this.reset();
    }
    reset() {
        const fs = this.fs;
        this.hp = Biquad.design('hp', 5, fs, BUTTER_Q);
        this.lp = Biquad.design('lp', 15, fs, BUTTER_Q);
        this.n = 0;
        this.b0 = 0; this.b1 = 0; this.b2 = 0; this.b3 = 0; this.b4 = 0;   // últimas 5 salidas del pasa-banda (b4 la última)
        this.win = Math.round(0.150 * fs);
        this.sqBuf = new Float64Array(this.win);
        this.sqSum = 0;
        this.mwiPrev = 0; this.mwiPrev2 = 0;
        this.slopeHist = new Float64Array(Math.round(0.1 * fs));   // |derivada| reciente (anillo), para la pendiente del QRS
        this.slopeI = 0;
        this.spk = 0; this.npk = 0; this.learnMax = 0; this.learnSum = 0;
        this.learn = 2 * fs;
        this.lastR = -Infinity; this.lastSlope = 0;
        this.rr = [];
        this.cand = null;            // mayor pico de ruido desde el último latido (searchback)
        this.refractory = Math.round(0.2 * fs);
        this.primed = false;
    }
    _rrAvg() {
        if (this.rr.length === 0) return 0;
        let s = 0;
        for (let i = 0; i < this.rr.length; i++) s += this.rr[i];
        return s / this.rr.length;
    }
    _slopeMax() {
        const sl = this.slopeHist;
        let m = -Infinity;
        for (let i = 0; i < sl.length; i++) if (sl[i] > m) m = sl[i];
        return m;
    }
    _accept(pos, peak, slope) {
        if (this.lastR > -Infinity) {
            const rr = pos - this.lastR;
            if (rr > this.refractory) { this.rr.push(rr); if (this.rr.length > 8) this.rr.shift(); }
        }
        this.lastR = pos;
        this.lastSlope = slope;
        this.spk = 0.125 * peak + 0.875 * this.spk;
        this.cand = null;
        return pos;
    }
    push(xv) {
        if (!this.primed) { this.hp.prime(xv); this.lp.prime(0); this.primed = true; }
        const bp = this.lp.step(this.hp.step(xv));
        // Ventana deslizante de 5 muestras en variables (sin copyWithin por muestra: esto corre 250 veces por segundo
        // de registro al copiar la sesión).
        this.b0 = this.b1; this.b1 = this.b2; this.b2 = this.b3; this.b3 = this.b4; this.b4 = bp;
        const d = (2 * this.b4 + this.b3 - this.b1 - 2 * this.b0) / 8;
        this.slopeHist[this.slopeI] = Math.abs(d);
        if (++this.slopeI === this.slopeHist.length) this.slopeI = 0;
        const sq = d * d;
        const k = this.n % this.win;
        this.sqSum += sq - this.sqBuf[k];
        this.sqBuf[k] = sq;
        const mwi = this.sqSum / this.win;
        const n = this.n++;
        let out = null;

        if (n < this.learn) {
            this.learnMax = Math.max(this.learnMax, mwi);
            this.learnSum += mwi;
            if (n === this.learn - 1) { this.spk = 0.25 * this.learnMax; this.npk = 0.5 * this.learnSum / this.learn; }
        } else if (this.mwiPrev > this.mwiPrev2 && this.mwiPrev >= mwi) {
            // Pico local del integrador en la muestra anterior. La R está ~ media ventana antes.
            const peak = this.mwiPrev;
            const pos = n - 1 - Math.round(this.win / 2);
            const thr = this.npk + 0.25 * (this.spk - this.npk);
            const slope = this._slopeMax();
            if (pos - this.lastR > this.refractory) {
                const isT = (pos - this.lastR) < 0.36 * this.fs && slope < 0.5 * this.lastSlope;
                if (peak > thr && !isT) {
                    out = this._accept(pos, peak, slope);
                } else {
                    this.npk = 0.125 * peak + 0.875 * this.npk;
                    if (peak > 0.5 * thr && (!this.cand || peak > this.cand.peak)) this.cand = { pos, peak, slope };
                }
            }
        }
        // Searchback: sin latido en 1,66 x RR medio, se toma el mayor candidato sobre medio umbral.
        if (out === null && this.cand && this.rr.length > 0) {
            const rrAvg = this._rrAvg();
            if (rrAvg > 0 && (n - this.lastR) > 1.66 * rrAvg) {
                out = this._accept(this.cand.pos, this.cand.peak, this.cand.slope);
            }
        }
        this.mwiPrev2 = this.mwiPrev;
        this.mwiPrev = mwi;
        return out;
    }
}

function median(a) {
    if (a.length === 0) return NaN;
    const s = Float64Array.from(a).sort();
    const m = s.length >> 1;
    return s.length & 1 ? s[m] : 0.5 * (s[m - 1] + s[m]);
}
function percentile(a, p) {
    if (a.length === 0) return NaN;
    const s = Float64Array.from(a).sort();
    return s[Math.min(s.length - 1, Math.max(0, Math.round(p * (s.length - 1))))];
}

// Algoritmo oscilométrico (port de nibp_algo.c del Holter): extremos de la AC filtrada, amplitud de
// cada media oscilación contra la presión suavizada, PAM en el máximo, PAS/PAD por razones fijas.
function iirBandpass(low, high, fs) {
    const dt = 1 / fs;
    const rcH = 1 / (2 * Math.PI * low), aH = rcH / (rcH + dt);
    const rcL = 1 / (2 * Math.PI * high), aL = dt / (rcL + dt);
    let xp = null, yp = 0, lp = null;
    return (xv) => {
        if (xp === null) { xp = xv; yp = 0; }
        const h = aH * (yp + xv - xp);
        xp = xv; yp = h;
        if (lp === null) { lp = h; return h; }
        lp = aL * h + (1 - aL) * lp;
        return lp;
    };
}
function rcLowpass(fc, fs) {
    const dt = 1 / fs, rc = 1 / (2 * Math.PI * fc), a = dt / (rc + dt);
    let y = null;
    return (xv) => (y = (y === null ? xv : y + a * (xv - y)));
}

function oscillometric(acCounts, cuffMmhg, fs, opt) {
    const o = Object.assign({ sbpRatio: 0.70, dbpRatio: 0.65, minAmp: 8, minSepS: 0.2, minBeats: 8,
                              minSide: 3, ppMin: 15, ppMax: 120 }, opt || {});
    const bp = iirBandpass(0.5, 5, fs), lp = rcLowpass(0.3, fs);
    const minSep = Math.round(o.minSepS * fs);
    const env = [];
    let last = null, lastSign = 0, prev = null, lastCuff = 0;
    for (let i = 0; i < acCounts.length; i++) {
        const a = bp(acCounts[i]);
        const p = lp(cuffMmhg[i]);
        if (last !== null) {
            const slope = a - last;
            const sign = slope > 0 ? 1 : (slope < 0 ? -1 : 0);
            if (sign !== 0 && lastSign !== 0 && sign !== lastSign) {
                const type = lastSign > 0 ? 1 : -1;
                const val = last, n = i - 1;
                if (!prev) prev = { type, val, n };
                else if (type === prev.type) {
                    if ((type > 0 && val > prev.val) || (type < 0 && val < prev.val)) prev = { type, val, n };
                } else if (n - prev.n >= minSep) {
                    const amp = Math.abs(val - prev.val);
                    if (amp >= o.minAmp) { env.push({ amp, p: lastCuff, i: n }); prev = { type, val, n }; }
                }
            }
            if (sign !== 0) lastSign = sign;
        }
        last = a; lastCuff = p;
    }
    const res = { env, status: 'ok' };
    if (env.length < 2 * o.minBeats) { res.status = 'pocos latidos'; return res; }
    let mi = 0;
    env.forEach((e, i) => { if (e.amp > env[mi].amp) mi = i; });
    const amax = env[mi].amp;
    res.maxIdx = mi;
    if (mi < o.minSide || env.length - 1 - mi < o.minSide) { res.status = 'pocos puntos a un lado del máximo'; return res; }
    let si = -1, di = -1;
    for (let i = 0; i < mi; i++) if (env[i].amp / amax >= o.sbpRatio) { si = i; break; }
    for (let i = mi + 1; i < env.length; i++) if (env[i].amp / amax <= o.dbpRatio) { di = i; break; }
    if (si <= 0) { res.status = 'sin cruce de PAS'; return res; }
    if (di < 0) { res.status = 'sin cruce de PAD'; return res; }
    res.map = env[mi].p; res.sbp = env[si].p; res.dbp = env[di].p;
    if (!(res.dbp < res.map && res.map < res.sbp)) res.status = 'orden PAD<PAM<PAS';
    else if (res.sbp - res.dbp < o.ppMin || res.sbp - res.dbp > o.ppMax) res.status = 'presión de pulso fuera de rango';
    return res;
}

// Análisis de un ciclo de presión a partir de sus pares DC/AC crudos (50 Hz).
function analyzeCycle(dc, ac, header) {
    const mvPerCode = (header && header.uvPerCode ? header.uvPerCode : 219.726) / 1000;
    const k = (header && header.prsMvPerMmhg) || 8.3333;
    const nz = Math.min(50, dc.length);   // 1 s de auto-cero al inicio de cada ciclo (válvula abierta)
    const zeroMv = median(dc.slice(0, nz).map((c) => c * mvPerCode));
    const mmhg = dc.map((c) => (c * mvPerCode - zeroMv) / k);
    let im = 0;
    mmhg.forEach((v, i) => { if (v > mmhg[im]) im = i; });
    // Desinflado: desde el máximo (incluye la retención, sin oscilaciones nuevas) hasta bajar de 40 mmHg.
    let ie = mmhg.length;
    for (let i = im; i < mmhg.length; i++) if (mmhg[i] < 40) { ie = i; break; }
    const est = oscillometric(ac.slice(im, ie), mmhg.slice(im, ie), 50);
    return { zeroMv, mmhg, peakIdx: im, endIdx: ie, peakMmhg: mmhg[im], est,
             rate: ie - im > 100 ? (mmhg[im + 50] - mmhg[ie - 1]) / ((ie - 1 - im - 50) / 50) : NaN };
}

// ------------------------------------------------------------
//  Réplica EXACTA del detector de onda R del Holter (MCU/ecg_analysis.c + MCU/filters.c), sobre el ECG crudo
//  de la SD. Mismas operaciones en el mismo orden y en float32 (Math.fround en cada suma y producto): el
//  firmware se compila sin FMA (-ffp-contract=off) y diseña los coeficientes en double, así que el resultado es
//  el mismo bit a bit. Lo comprueban test/test_mcu_replica.js (contra el C real, compilado en el PC) y, en
//  terreno, las marcas de latido que el Holter guarda en la SD desde el formato v4 (bit 14 de cada muestra).
//
//  push(code, lead) por cada muestra QUE EL HOLTER ANALIZÓ, en orden; gap() donde faltan muestras (buffer
//  perdido: el MCU no reinicia los filtros, solo corta el historial de R-R). Devuelve null o, si el detector
//  informa un latido en esta muestra, { hr } (FC que publicaría el Holter tras ese latido; 0 = sin FC).
//  El latido se informa al cerrar la ventana de pico: MCU_ECG.R_REPORT_DELAY muestras después del cruce.
//  Valores DERIVADOS de MCU/app_config.h (la prueba los compara con los del firmware).
// ------------------------------------------------------------
const f32 = Math.fround;
const MCU_ECG = {
    FS: 250,
    NOTCH_F0: 50, NOTCH_SECTIONS: 2, NOTCH_Q: 4,
    HP_FC: 7, HP_Q: f32(0.70710678),
    FIR_TAPS: 50, FIR_FC: 25,
    REFRACTORY: 50, PEAK_WINDOW: 20, LEARN: 500, SEARCHBACK: 500,
    THRESHOLD_FRAC: f32(0.4), SPK_ALPHA: f32(0.25), NOISE_K: f32(8), MIN_THRESHOLD: f32(16),
    SAT_LOW: 682, SAT_HIGH: 14336, SAT_BLANK: 25, STEP_CODES: 4551, MAX_CODE: 16383,
    HR_MEDIAN_BEATS: 5, RR_LOW: f32(0.6), RR_HIGH: f32(1.6), RR_RESET: 3, HR_MIN: 20, HR_MAX: 300, HR_STALE: 1500,
};
MCU_ECG.R_REPORT_DELAY = MCU_ECG.PEAK_WINDOW - 1;   // muestras entre el cruce de umbral y el aviso del latido
// Muestras entre la R (en el ECG crudo) y el aviso del latido: retardo del FIR (24.5) + ventana de pico, menos lo que
// el cruce de umbral se adelanta al pico. Medido sobre el vector de referencia (test/test_mcu_replica.js).
const MCU_R_OFFSET = 38;

class McuBiquad {
    // Diseño (RBJ) en double y redondeo a float, como filters.c.
    static design(kind, f0, q, fs) {
        const w0 = 2.0 * Math.PI * f0 / fs;
        const c = Math.cos(w0), al = Math.sin(w0) / (2.0 * q);
        const bq = new McuBiquad();
        let b0, b1, b2;
        if (kind === 'notch') { b0 = 1.0; b1 = -2.0 * c; b2 = 1.0; } else { b0 = 0.5 * (1.0 + c); b1 = -(1.0 + c); b2 = 0.5 * (1.0 + c); }
        const a0 = 1.0 + al, a1 = -2.0 * c, a2 = 1.0 - al;
        bq.b0 = f32(b0 / a0); bq.b1 = f32(b1 / a0); bq.b2 = f32(b2 / a0); bq.a1 = f32(a1 / a0); bq.a2 = f32(a2 / a0);
        bq.z1 = 0; bq.z2 = 0;
        return bq;
    }
    prime(x0) {
        const y = f32(f32(x0 * f32(f32(this.b0 + this.b1) + this.b2)) / f32(f32(1 + this.a1) + this.a2));
        this.z2 = f32(f32(this.b2 * x0) - f32(this.a2 * y));
        this.z1 = f32(f32(f32(this.b1 * x0) - f32(this.a1 * y)) + this.z2);
        return y;
    }
    apply(x) {
        const y = f32(f32(this.b0 * x) + this.z1);
        this.z1 = f32(f32(f32(this.b1 * x) - f32(this.a1 * y)) + this.z2);
        this.z2 = f32(f32(this.b2 * x) - f32(this.a2 * y));
        return y;
    }
}

class McuFir {
    constructor(taps, fc, fs) {
        const m = 0.5 * (taps - 1), wc = 2.0 * Math.PI * fc / fs;
        this.n = taps; this.h = new Float32Array(taps); this.x = new Float32Array(taps); this.idx = 0;
        let sum = 0;
        for (let k = 0; k < taps; k++) {
            const d = k - m;
            const ideal = Math.abs(d) < 1e-6 ? wc / Math.PI : Math.sin(wc * d) / (Math.PI * d);
            const w = 0.54 - 0.46 * Math.cos(2.0 * Math.PI * k / (taps - 1));
            this.h[k] = f32(ideal * w);
            sum = f32(sum + this.h[k]);
        }
        for (let k = 0; k < taps; k++) this.h[k] = f32(this.h[k] / sum);
    }
    prime(x0) { this.x.fill(x0); this.idx = 0; }
    apply(xv) {
        const n = this.n, idx = this.idx, h = this.h, x = this.x;
        let acc = 0, k = 0;
        x[idx] = xv;
        for (let i = idx; i >= 0; i--) acc = f32(acc + f32(h[k++] * x[i]));
        for (let i = n - 1; i > idx; i--) acc = f32(acc + f32(h[k++] * x[i]));
        this.idx = (idx + 1 === n) ? 0 : idx + 1;
        return acc;
    }
}

class McuEcgReplica {
    constructor(cfg) {
        const C = this.C = Object.assign({}, MCU_ECG, cfg || {});
        this.notch = [];
        for (let k = 0; k < C.NOTCH_SECTIONS; k++) this.notch.push(McuBiquad.design('notch', f32((k + 1) * C.NOTCH_F0), C.NOTCH_Q, C.FS));
        this.hp = McuBiquad.design('hp', C.HP_FC, C.HP_Q, C.FS);
        this.lp = new McuFir(C.FIR_TAPS, C.FIR_FC, C.FS);
        this.rrBuf = [];
        this.sessionStart();
    }
    // ecg_analysis_start(): todo el estado de la sesión a cero.
    sessionStart() {
        this.primed = false;
        this._resetDetector();
        this.hrPublished = false; this.hr = 0;
        this.havePrevRaw = false; this.prevRaw = 0; this.blanked = false; this.satRun = 0;
    }
    _resetDetector() {   // reset_r_wave_detector()
        const C = this.C;
        this.d = { prev: 0, haveP: false, n: 0, maxD: 0, spk: 0, nrm: f32(C.MIN_THRESHOLD / C.NOISE_K),
                   since: C.REFRACTORY, miss: 0, win: 0, peak: 0, crossNr: 0 };
        this.havePrevR = false;
        this._hrResetHistory();
    }
    _hrResetHistory() { this.rrBuf.length = 0; this.outRun = 0; }
    _withdraw() { if (this.hrPublished) { this.hrPublished = false; this.hr = 0; } }
    _invalidate() { this.havePrevR = false; this._hrResetHistory(); this._withdraw(); }
    _restart() { this.primed = false; this._resetDetector(); this._invalidate(); }   // signal_restart()
    // Hueco en el muestreo (rr_history_break()).
    gap() { this.havePrevR = false; this.rrBuf.length = 0; this.outRun = 0; }

    _chain(x) {
        if (!this.primed) {
            let v = x;
            for (const s of this.notch) v = s.prime(v);
            v = this.hp.prime(v);
            this.lp.prime(v);
            this.primed = true;
        }
        let v = x;
        for (const s of this.notch) v = s.apply(v);
        v = this.hp.apply(v);
        return this.lp.apply(v);
    }

    _detect(fs) {   // detect_r_wave(): devuelve NR o -1
        const C = this.C, r = this.d;
        if (!r.haveP) { r.prev = fs; r.haveP = true; return -1; }
        const d = Math.abs(f32(fs - r.prev));
        r.prev = fs;
        r.n++;
        if (r.win === 0 && r.since >= C.REFRACTORY) {
            const cap = f32(f32(3 * r.nrm) + 2);
            r.nrm = f32(r.nrm + f32(f32(Math.min(d, cap) - r.nrm) / 64));
        }
        r.since++;
        if (r.n <= C.LEARN) {
            r.maxD = Math.max(r.maxD, d);
            if (r.n === C.LEARN) r.spk = f32(0.5 * r.maxD);
            return -1;
        }
        if (r.win > 0) {
            r.peak = Math.max(r.peak, d);
            if (--r.win === 0) {
                let pk = r.peak;
                if (r.spk > 0) {
                    pk = Math.min(pk, f32(2 * r.spk));
                    r.spk = f32(r.spk + f32(C.SPK_ALPHA * f32(pk - r.spk)));
                } else {
                    r.spk = pk;
                }
                r.miss = 0;
                return r.crossNr;
            }
            return -1;
        }
        let thr = Math.max(C.MIN_THRESHOLD, f32(C.NOISE_K * r.nrm));
        thr = Math.max(thr, f32(C.THRESHOLD_FRAC * r.spk));
        if (d > thr && r.since >= C.REFRACTORY) {
            r.crossNr = r.since; r.since = 0; r.win = C.PEAK_WINDOW - 1; r.peak = d;
            return -1;
        }
        if (++r.miss >= C.SEARCHBACK) { r.spk = f32(r.spk * 0.5); r.miss = C.SEARCHBACK / 2; }
        return -1;
    }

    _rrMedian() {
        const s = this.rrBuf.slice().sort((a, b) => a - b), n = s.length;
        return (n & 1) ? f32(s[n >> 1]) : f32(0.5 * f32(s[n / 2 - 1] + s[n / 2]));
    }
    _onBeat(nr) {   // hr_on_beat() (sin alarmas)
        const C = this.C;
        if (this.rrBuf.length >= 3) {
            const med = this._rrMedian();
            if (nr < f32(C.RR_LOW * med) || nr > f32(C.RR_HIGH * med)) {
                if (++this.outRun < C.RR_RESET) return;
                this.rrBuf.length = 0;
            }
        }
        this.outRun = 0;
        if (this.rrBuf.length >= C.HR_MEDIAN_BEATS) this.rrBuf.shift();
        this.rrBuf.push(nr);
        if (this.rrBuf.length < 3) return;
        const hrf = f32(f32(60 * C.FS) / this._rrMedian());
        if (hrf < C.HR_MIN || hrf > C.HR_MAX) return;
        const bpm = Math.trunc(f32(hrf + 0.5)) & 0xFFFF;
        this.hr = bpm; this.hrPublished = bpm !== 0;
    }

    // Estado completo (para retomar el procesamiento incremental tras recargar la página sin perder la exactitud).
    snapshot() {
        return {
            primed: this.primed, notch: this.notch.map((s) => [s.z1, s.z2]), hp: [this.hp.z1, this.hp.z2],
            lpx: Array.from(this.lp.x), lpi: this.lp.idx, d: Object.assign({}, this.d), havePrevR: this.havePrevR,
            rr: this.rrBuf.slice(), outRun: this.outRun, hrPublished: this.hrPublished, hr: this.hr,
            havePrevRaw: this.havePrevRaw, prevRaw: this.prevRaw, blanked: this.blanked, satRun: this.satRun,
        };
    }
    restore(s) {
        this.primed = s.primed;
        s.notch.forEach((z, k) => { this.notch[k].z1 = z[0]; this.notch[k].z2 = z[1]; });
        this.hp.z1 = s.hp[0]; this.hp.z2 = s.hp[1];
        this.lp.x.set(s.lpx); this.lp.idx = s.lpi;
        this.d = Object.assign({}, s.d); this.havePrevR = s.havePrevR;
        this.rrBuf = s.rr.slice(); this.outRun = s.outRun; this.hrPublished = s.hrPublished; this.hr = s.hr;
        this.havePrevRaw = s.havePrevRaw; this.prevRaw = s.prevRaw; this.blanked = s.blanked; this.satRun = s.satRun;
    }

    // process_one_sample(): code = código acotado 0..16383 (el de la SD), lead = electrodo suelto en la muestra.
    push(code, lead) {
        const C = this.C;
        const raw = Math.min(Math.max(code, 0), C.MAX_CODE);
        if (raw <= C.SAT_LOW || raw >= C.SAT_HIGH) this.satRun++; else this.satRun = 0;
        const saturated = this.satRun >= C.SAT_BLANK;
        const blank = !!lead || saturated;
        if (blank) {
            if (!this.blanked) this._restart();
        } else if (this.blanked) {
            this._restart();
        } else if (this.havePrevRaw && Math.abs(raw - this.prevRaw) > C.STEP_CODES) {
            this._restart();
        }
        this.blanked = blank; this.prevRaw = raw; this.havePrevRaw = true;
        const filtered = this._chain(raw);
        let out = null;
        if (!blank) {
            const nr = this._detect(filtered);
            if (nr >= 0) {
                if (this.havePrevR && nr > 0) this._onBeat(nr);
                this.havePrevR = true;
                out = { hr: this.hr };
            }
        }
        if (this.hrPublished && this.d.since >= C.HR_STALE) this._invalidate();
        return out;
    }
}

// ------------------------------------------------------------
//  Procesador incremental de un archivo: recorre las tramas en orden y produce
//  el resumen por minuto (FC local), los eventos y los ciclos de presión.
// ------------------------------------------------------------
class FileProcessor {
    // nonEcgFrom: las tramas de presión y eventos con número <= nonEcgFrom se ignoran (las procesa el camino
    // prioritario). -1 = procesar todo (Holter sin índice prioritario); Infinity = solo ECG.
    constructor(header, nonEcgFrom) {
        this.header = header || null;
        this.nonEcgFrom = (nonEcgFrom === undefined) ? -1 : nonEcgFrom;
        this.fs = (header && header.fsHz) || 250;
        this.det = new QrsDetector(this.fs);
        this.expIdx = null;          // índice de muestra esperado (continuidad del ECG)
        this.minute = null;          // acumulador del minuto en curso
        this.prevBeat = null;        // índice absoluto de la R anterior
        this.cycle = null;           // ciclo de presión en curso
        // Réplica exacta del detector del Holter (McuEcgReplica): latidos y FC tal como los informó el firmware.
        this.rep = new McuEcgReplica();
        this.repIdx = null;          // índice de muestra esperado por la réplica (continuidad)
        this.repInGap = false;
        this.repExact = null;        // true si el archivo empieza con la sesión (muestra 0): réplica exacta
    }
    setHeader(h) { this.header = h; this.fs = h.fsHz || 250; }

    repSnapshot(at) { return { at, rep: this.rep.snapshot(), idx: this.repIdx, gap: this.repInGap, exact: this.repExact }; }
    repRestore(s) { this.rep.restore(s.rep); this.repIdx = s.idx; this.repInGap = s.gap; this.repExact = s.exact; }

    _newMinute(m) {
        return { minute: m, rr: [], ecgSec: 0, leadSec: 0, noData: 0, frames: [], idxs: [], firstFrame: null,
                 mcuB: [], mcuHr: [], mcuK: [] };
    }

    // Devuelve { minutes: [...completos], events: [...], cycle: ciclo actualizado o null, checkpoint }
    processFrame(frameNo, u8) {
        const fi = frameInfo(u8);
        const out = { minutes: [], events: [], cycle: null, checkpoint: null };
        if (fi.type === T.HEADER) { this.setHeader(parseHeader(u8)); return out; }
        if ((fi.type === T.EVT || fi.type === T.PRS) && frameNo <= this.nonEcgFrom) return out;
        if (fi.type === T.EVT) {
            parseEvents(u8).forEach((e, i) => out.events.push(Object.assign({ frame: frameNo, i }, e)));
            return out;
        }
        if (fi.type === T.PRS) {
            // Retomado de la base al recargar: lo ya incluido no se vuelve a sumar.
            if (this.cycle && this.cycle.frames.length && frameNo <= this.cycle.frames[this.cycle.frames.length - 1]) {
                return out;
            }
            const s = prsSamples(u8);
            const idxEnd = fi.idx + 5 * s.n;
            // Mismo ciclo si la trama sigue a la anterior con menos de 5 s de hueco.
            if (!this.cycle || fi.idx - this.cycle.idxEnd > 5 * this.fs) {
                this.cycle = { first: frameNo, t0: fi.t, idx0: fi.idx, frames: [], n: 0 };
            }
            this.cycle.frames.push(frameNo);
            this.cycle.idxEnd = idxEnd;
            this.cycle.n += s.n;
            this.cycle.t1 = fi.t + Math.round(s.n / 50);
            out.cycle = Object.assign({}, this.cycle, { frames: this.cycle.frames.slice() });
            return out;
        }
        if (fi.type !== T.ECG) return out;

        // ECG: continuidad por índice; un hueco reinicia el detector.
        if (this.expIdx !== null && fi.idx !== this.expIdx) { this.det.reset(); this.prevBeat = null; }
        this.expIdx = fi.idx + ECG_PER_FRAME;
        const minute = Math.floor(fi.t / 60) * 60;
        if (this.minute && this.minute.minute !== minute) {
            out.minutes.push(this._finish(this.minute));
            out.checkpoint = frameNo;   // al recargar, se reprocesa desde aquí (el minuto que empieza)
            out.repState = this.repSnapshot(frameNo);   // con la réplica tal como estaba antes de esta trama
            this.minute = null;
        }
        if (!this.minute) { this.minute = this._newMinute(minute); this.minute.firstFrame = frameNo; }
        const m = this.minute;
        m.frames.push(frameNo);
        m.idxs.push(fi.idx);
        const lead = (fi.flags & FLAG.LEADOFF) !== 0;
        // Réplica del detector del Holter: sobre las MISMAS muestras que analizó (código y electrodo suelto por
        // muestra, formato v4) y con los huecos como el firmware (sin reiniciar filtros). Marcas del Holter: bit 14.
        const mk = ecgSamplesMarked(u8);
        if (this.repExact === null) this.repExact = fi.idx === 0;
        // Archivos v3 (firmware anterior): sin electrodo suelto por muestra, se usa la bandera de la trama.
        const perSample = !!(this.header && this.header.version >= 4);
        const frameLead = (fi.flags & FLAG.LEADOFF) !== 0;
        if (this.repIdx !== null && fi.idx !== this.repIdx && !this.repInGap) { this.rep.gap(); this.repInGap = true; }
        for (let i = 0; i < ECG_PER_FRAME; i++) {
            const abs = fi.idx + i;
            if (mk.code[i] === NO_DATA) { if (!this.repInGap) this.rep.gap(); this.repInGap = true; continue; }
            this.repInGap = false;
            if (mk.rmark[i]) m.mcuK.push(abs);
            const r = this.rep.push(mk.code[i], perSample ? mk.lead[i] === 1 : frameLead);
            if (r) { m.mcuB.push(abs); m.mcuHr.push(r.hr); }
        }
        this.repIdx = fi.idx + ECG_PER_FRAME;

        const s = mk.code;
        let valid = 0;
        for (let i = 0; i < s.length; i++) {
            if (s[i] === NO_DATA) { this.det.reset(); this.prevBeat = null; m.noData++; continue; }
            valid++;
            const r = this.det.push(s[i]);
            if (r !== null && !lead) {
                const abs = fi.idx + i - (this.det.n - 1 - r);
                if (this.prevBeat !== null) {
                    const rr = (abs - this.prevBeat) / this.fs;
                    if (rr >= 0.25 && rr <= 3) m.rr.push(rr);
                }
                this.prevBeat = abs;
            }
        }
        m.ecgSec += valid / this.fs;
        if (lead) { m.leadSec += valid / this.fs; this.prevBeat = null; }
        return out;
    }

    // Minuto en curso (parcial) para mostrar sin esperar a que termine.
    partial() { return this.minute ? this._finish(this.minute, true) : null; }

    _finish(m, partial) {
        // FC por latido; se descartan R-R incompatibles con la mediana local (latido espurio o perdido).
        const med = median(m.rr);
        const rr = m.rr.filter((v) => v > 0.6 * med && v < 1.6 * med);
        const hr = rr.map((v) => 60 / v);
        return { minute: m.minute, beats: rr.length, hrMed: hr.length >= 3 ? median(hr) : null,
                 hrP10: hr.length >= 3 ? percentile(hr, 0.1) : null, hrP90: hr.length >= 3 ? percentile(hr, 0.9) : null,
                 ecgSec: Math.round(m.ecgSec), leadSec: Math.round(m.leadSec), frames: m.frames.slice(),
                 idxs: m.idxs.slice(), partial: !!partial,
                 // Réplica del detector del Holter: aviso de cada latido (índice de muestra), FC publicada tras él, y
                 // las marcas que el Holter dejó en la SD (v4; vacío en archivos anteriores). exact: desde la muestra 0.
                 mcu: { b: m.mcuB.slice(), hr: m.mcuHr.slice(), k: m.mcuK.slice(),
                        exact: this.repExact === true && !!(this.header && this.header.version >= 4) } };
    }
}

// ------------------------------------------------------------
//  3) Almacén local (IndexedDB)
// ------------------------------------------------------------
const DB_NAME = 'holter-historico';
const DB_VERSION = 1;
const fileKey = (session, file) => `S${session}_F${file}`;

function reqP(r) { return new Promise((res, rej) => { r.onsuccess = () => res(r.result); r.onerror = () => rej(r.error); }); }
function txDone(tx) { return new Promise((res, rej) => { tx.oncomplete = () => res(); tx.onerror = () => rej(tx.error); tx.onabort = () => rej(tx.error); }); }

class Store {
    constructor(idb) { this.idb = idb || (typeof indexedDB !== 'undefined' ? indexedDB : null); this.db = null; }
    async open() {
        if (!this.idb) throw new Error('IndexedDB no disponible en este navegador');
        const r = this.idb.open(DB_NAME, DB_VERSION);
        r.onupgradeneeded = () => {
            const db = r.result;
            db.createObjectStore('files', { keyPath: 'key' });
            db.createObjectStore('frames');                       // clave [fileKey, n] -> ArrayBuffer(512)
            db.createObjectStore('minutes', { keyPath: ['key', 'minute'] });
            db.createObjectStore('events', { keyPath: ['key', 'frame', 'i'] });
            db.createObjectStore('cycles', { keyPath: ['key', 'first'] });
        };
        this.db = await reqP(r);
        return this;
    }
    async getFile(key) { return reqP(this.db.transaction('files').objectStore('files').get(key)); }
    async putFile(rec) { const tx = this.db.transaction('files', 'readwrite'); tx.objectStore('files').put(rec); return txDone(tx); }
    async listFiles() { return reqP(this.db.transaction('files').objectStore('files').getAll()); }

    // Guarda tramas en UNA transacción; devuelve el nuevo contiguo (tramas 0..contig-1 presentes).
    async putFrames(key, frames, contig) {
        const tx = this.db.transaction(['frames'], 'readwrite');
        const st = tx.objectStore('frames');
        frames.forEach((f) => st.put(f.buf, [key, f.n]));
        await txDone(tx);
        // Avance del contiguo: mira las claves siguientes (pueden haber llegado fuera de orden).
        const st2 = this.db.transaction('frames').objectStore('frames');
        let c = contig;
        for (;;) {
            const k = await reqP(st2.getKey([key, c]));
            if (k === undefined) break;
            c++;
        }
        return c;
    }
    async getFrame(key, n) { return reqP(this.db.transaction('frames').objectStore('frames').get([key, n])); }
    async getFrames(key, list) {
        const st = this.db.transaction('frames').objectStore('frames');
        return Promise.all(list.map((n) => reqP(st.get([key, n]))));
    }
    async getFrameRange(key, from, to) {
        const st = this.db.transaction('frames').objectStore('frames');
        return reqP(st.getAll(IDBKeyRange.bound([key, from], [key, to - 1])));
    }
    async putDerived(key, res) {
        const tx = this.db.transaction(['minutes', 'events', 'cycles'], 'readwrite');
        res.minutes.forEach((m) => tx.objectStore('minutes').put(Object.assign({ key }, m)));
        res.events.forEach((e) => tx.objectStore('events').put(Object.assign({ key }, e)));
        res.cycles.forEach((c) => tx.objectStore('cycles').put(Object.assign({ key }, c)));
        return txDone(tx);
    }
    async getAll(store, key) {
        const range = IDBKeyRange.bound([key], [key, []]);
        return reqP(this.db.transaction(store).objectStore(store).getAll(range));
    }
    // Lo de un archivo desde una clave en adelante (inclusive): lower = [minute] en 'minutes', [frame] en 'events',
    // [first] en 'cycles'. El registro de la sesión lee así solo lo nuevo en cada refresco, no la sesión entera.
    async getAllFrom(store, key, lower) {
        const range = IDBKeyRange.bound([key, ...lower], [key, []]);
        return reqP(this.db.transaction(store).objectStore(store).getAll(range));
    }
    async deleteFile(key) {
        const tx = this.db.transaction(['files', 'frames', 'minutes', 'events', 'cycles'], 'readwrite');
        tx.objectStore('files').delete(key);
        tx.objectStore('frames').delete(IDBKeyRange.bound([key, 0], [key, Infinity]));
        ['minutes', 'events', 'cycles'].forEach((s) => tx.objectStore(s).delete(IDBKeyRange.bound([key], [key, []])));
        return txDone(tx);
    }
}

// ------------------------------------------------------------
//  4) Motor de sincronización
// ------------------------------------------------------------
const FLUSH_MS = 500;           // las tramas recibidas se guardan juntas cada medio segundo
// "Atascado" = lo copiado en orden (o el rango prioritario) no avanza aunque falte algo. NO alcanza con que
// lleguen tramas: con la sesión en vivo siempre llega alguna nueva, y un hueco (o un borrado) quedaría sin
// reparar para siempre. El pedido repetido reenvía desde lo primero que falta hacia adelante.
const STALL_MS = 12000;
const REPOST_MIN_MS = 8000;     // separación mínima entre pedidos repetidos

class SyncEngine {
    // opts: { store, post(url, body) -> Promise<Response>, onChange(status), now() }
    constructor(opts) {
        this.store = opts.store;
        this.post = opts.post;
        this.onChange = opts.onChange || (() => {});
        this.now = opts.now || (() => Date.now());
        this.files = new Map();     // key -> registro de archivo (copia en memoria)
        this.procs = new Map();     // key -> FileProcessor del ECG (en orden)
        this.pprocs = new Map();    // key -> FileProcessor de lo prioritario (presión, eventos; por rango)
        this.prioPend = new Map();  // key -> Map(rango -> trama) llegadas fuera de orden
        this.pending = [];          // tramas recibidas aún no guardadas
        this.holter = null;         // { session, file, frames }
        this.lastPostMs = -Infinity;
        this.lastPost = null;
        this.lastFrameMs = -Infinity;
        this.progress = new Map();  // key -> { contig, prio, ecgMs, prioMs }: último avance de cada cola
        this.rxBytes = 0; this.rateT0 = this.now(); this.rate = 0;
        this.busy = false;
        this.ready = false;
        this.error = null;
    }

    async init() {
        try {
            for (const f of await this.store.listFiles()) this.files.set(f.key, f);
            this.ready = true;
        } catch (err) {
            this.error = String(err && err.message ? err.message : err);
        }
        this._emit();
        return this;
    }

    _file(session, file) {
        const key = fileKey(session, file);
        let f = this.files.get(key);
        if (!f) {
            f = { key, session, file, contig: 0, total: 0, procNext: 0, header: null, startEpoch: session,
                  lastT: session, updated: this.now(), closed: false,
                  // Copia prioritaria (presión y eventos primero): rango siguiente que falta, total del Holter,
                  // última trama procesada por ese camino y si el índice del Holter se desbordó.
                  prioMode: false, prioNext: 0, prioTotal: 0, prioLastFrame: -1, prioOver: false };
            this.files.set(key, f);
        }
        return f;
    }

    // Telemetría del WebSocket (JSON): qué archivo graba el Holter, cuántas tramas tiene y qué hace el Nodo.
    onTelemetry(d) {
        if (!this.ready) return;
        const now = this.now();
        if (typeof d.sd_session === 'number' && d.sd_session > 0 && typeof d.sd_frames === 'number') {
            this.holter = { session: d.sd_session, file: d.sd_file || 0, frames: d.sd_frames,
                            prio: typeof d.sd_prio === 'number' ? d.sd_prio : null };
            const f = this._file(this.holter.session, this.holter.file);
            if (this.holter.frames > f.total) f.total = this.holter.frames;
            if (this.holter.prio !== null) {
                f.prioMode = true;
                f.prioTotal = Math.max(f.prioTotal, this.holter.prio);
                f.prioOver = d.sd_prio_over === true;
            }
            const ecgBehind = f.total > f.contig;
            const prioBehind = f.prioMode && f.prioTotal > f.prioNext;
            const behind = ecgBehind || prioBehind;
            const s = d.sync || {};
            const nodeTarget = s.target && s.session === f.session && s.file === f.file;
            // Avance de cada cola (no "llegan tramas", ver STALL_MS).
            const pg = this._noteProgress(f);
            const since = (t) => now - Math.max(t, this.lastPostMs);
            const prioMoving = prioBehind && since(pg.prioMs) <= STALL_MS;
            // El Nodo sirve primero lo prioritario: mientras eso avanza, que el ECG esté quieto es normal.
            const stalled = (prioBehind && since(pg.prioMs) > STALL_MS) ||
                            (ecgBehind && !prioMoving && since(pg.ecgMs) > STALL_MS);
            const nodeBehindUs = nodeTarget && behind &&
                (s.next < f.contig || (f.prioMode && typeof s.pnext === 'number' && s.pnext < f.prioNext));
            if (behind && (!nodeTarget || stalled || nodeBehindUs) && now - this.lastPostMs > REPOST_MIN_MS) {
                this._request(f);
            }
        } else {
            this.holter = null;
        }
        this._emit();
    }

    // Registra cuándo avanzó por última vez cada cola (contiguo del ECG / rango prioritario) de un archivo.
    _noteProgress(f) {
        const now = this.now();
        let pg = this.progress.get(f.key);
        if (!pg) { pg = { contig: f.contig, prio: f.prioNext, ecgMs: now, prioMs: now }; this.progress.set(f.key, pg); }
        if (f.contig > pg.contig) { pg.contig = f.contig; pg.ecgMs = now; }
        if (f.prioNext > pg.prio) { pg.prio = f.prioNext; pg.prioMs = now; }
        return pg;
    }

    _request(f) {
        this.lastPostMs = this.now();
        this.lastPost = { session: f.session, file: f.file, from: f.contig, prio: f.prioNext };
        Promise.resolve(this.post('/api/sync', this.lastPost)).catch(() => {});
    }

    // Mensaje binario del WebSocket con una trama del histórico.
    onBinary(buf) {
        const u8 = new Uint8Array(buf);
        if (u8.length < WS_HDR + FRAME || u8[0] !== WS_MAGIC || u8[1] !== WS_VERSION) return false;
        const session = rd32(u8, 2), file = u8[6], n = rd32(u8, 7), rank = rd32(u8, 11);
        const frame = u8.slice(WS_HDR, WS_HDR + FRAME);
        if (!frameOk(frame)) return false;
        this.pending.push({ key: fileKey(session, file), session, file, n, rank, buf: frame.buffer });
        this.lastFrameMs = this.now();
        this.rxBytes += FRAME;
        if (!this.timer) this.timer = setTimeout(() => { this.timer = null; this.flush(); }, FLUSH_MS);
        return true;
    }

    async flush() {
        if (this.busy || this.pending.length === 0) return;
        this.busy = true;
        const batch = this.pending.splice(0);
        try {
            const byKey = new Map();
            batch.forEach((b) => { if (!byKey.has(b.key)) byKey.set(b.key, []); byKey.get(b.key).push(b); });
            for (const [key, list] of byKey) {
                const f = this._file(list[0].session, list[0].file);
                f.contig = await this.store.putFrames(key, list, f.contig);
                if (f.contig > f.total) f.total = f.contig;
                f.updated = this.now();
                await this._processPrio(f, list.filter((b) => b.rank !== RANK_NONE));
                await this._process(f);
                await this.store.putFile(f);
                this._noteProgress(f);
            }
            this.error = null;   // un guardado correcto borra el error anterior
        } catch (err) {
            // Lo que no se guardó no se pierde: el contiguo no avanzó y se vuelve a pedir (ver STALL_MS).
            this.quotaFull = !!(err && (err.name === 'QuotaExceededError' || /quota/i.test(String(err.message || ''))));
            this.error = String(err && err.message ? err.message : err);
        }
        const now = this.now();
        if (now - this.rateT0 >= 5000) { this.rate = this.rxBytes * 1000 / (now - this.rateT0); this.rxBytes = 0; this.rateT0 = now; }
        this.busy = false;
        this._emit();
        if (this.pending.length) this.flush();
    }

    // Camino prioritario: las tramas de presión y eventos llegan por rango (en orden de escritura) antes que el
    // ECG; se procesan apenas forman una secuencia sin huecos, así los ciclos de presión y los eventos quedan
    // completos aunque el ECG esté horas atrasado.
    async _processPrio(f, list) {
        if (list.length === 0 && !this.prioPend.has(f.key)) return;
        let pend = this.prioPend.get(f.key);
        if (!pend) { pend = new Map(); this.prioPend.set(f.key, pend); }
        list.forEach((b) => { if (b.rank >= f.prioNext) pend.set(b.rank, b); });
        if (!pend.has(f.prioNext)) return;
        let p = this.pprocs.get(f.key);
        if (!p) {
            p = new FileProcessor(f.header, -1);
            const cycles = await this.store.getAll('cycles', f.key);
            if (cycles.length) {
                const last = cycles[cycles.length - 1];
                if (last.frames[last.frames.length - 1] === f.prioLastFrame) p.cycle = last;
            }
            this.pprocs.set(f.key, p);
        }
        const res = { minutes: [], events: [], cycles: [] };
        while (pend.has(f.prioNext)) {
            const b = pend.get(f.prioNext);
            pend.delete(f.prioNext);
            const u8 = new Uint8Array(b.buf);
            const fi = frameInfo(u8);
            if (fi.type === T.HEADER) { f.header = parseHeader(u8); p.setHeader(f.header); }
            const r = p.processFrame(b.n, u8);
            res.events.push(...r.events);
            if (r.cycle) {
                const prev = res.cycles.findIndex((c) => c.first === r.cycle.first);
                if (prev >= 0) res.cycles[prev] = r.cycle; else res.cycles.push(r.cycle);
            }
            if (fi.t > 0 && fi.type !== T.HEADER) f.lastT = Math.max(f.lastT || 0, fi.t);
            if (fi.type === T.CLOSE) f.closed = true;
            f.prioLastFrame = b.n;
            f.prioNext++;
        }
        if (res.events.length || res.cycles.length) await this.store.putDerived(f.key, res);
    }

    // Procesa en orden las tramas contiguas nuevas: FC por minuto y, si el Holter no tiene índice prioritario
    // (o se desbordó), también eventos y ciclos de presión.
    async _process(f) {
        let p = this.procs.get(f.key);
        if (p) p.nonEcgFrom = !f.prioMode ? -1 : (f.prioOver ? f.prioLastFrame : Infinity);
        if (!p) {
            p = new FileProcessor(f.header, !f.prioMode ? -1 : (f.prioOver ? f.prioLastFrame : Infinity));
            if (!f.header && f.contig > 0) {
                const h = await this.store.getFrame(f.key, 0);
                if (h) { f.header = parseHeader(new Uint8Array(h)); p.setHeader(f.header); }
            }
            // Ciclo de presión que quedó abierto al recargar: se retoma.
            const cycles = await this.store.getAll('cycles', f.key);
            if (cycles.length) {
                const last = cycles[cycles.length - 1];
                if (last.frames[last.frames.length - 1] >= f.procNext - 200) { p.cycle = last; }
            }
            // Réplica del detector: se retoma con el estado guardado en el mismo punto (exacta tras recargar).
            if (f.repState && f.repState.at === f.procNext) p.repRestore(f.repState);
            this.procs.set(f.key, p);
            f.cursor = f.procNext;
        }
        const res = { minutes: [], events: [], cycles: [] };
        while (f.cursor < f.contig) {
            const end = Math.min(f.contig, f.cursor + 600);
            const bufs = await this.store.getFrameRange(f.key, f.cursor, end);
            for (let i = 0; i < bufs.length; i++) {
                const n = f.cursor + i;
                const u8 = new Uint8Array(bufs[i]);
                if (n === 0 && frameInfo(u8).type === T.HEADER) f.header = parseHeader(u8);
                const r = p.processFrame(n, u8);
                res.minutes.push(...r.minutes);
                res.events.push(...r.events);
                if (r.cycle) {
                    const prev = res.cycles.findIndex((c) => c.first === r.cycle.first);
                    if (prev >= 0) res.cycles[prev] = r.cycle; else res.cycles.push(r.cycle);
                }
                if (r.checkpoint !== null) { f.procNext = r.checkpoint; f.repState = r.repState; }
                const fi = frameInfo(u8);
                if (fi.t > 0 && fi.type !== T.HEADER) f.lastT = Math.max(f.lastT || 0, fi.t);
                if (fi.type === T.CLOSE) f.closed = true;
            }
            f.cursor += bufs.length;
            if (bufs.length === 0) break;
        }
        const part = p.partial();
        if (part) res.minutes.push(part);
        if (res.minutes.length || res.events.length || res.cycles.length) await this.store.putDerived(f.key, res);
    }

    status() {
        const h = this.holter;
        const f = h ? this.files.get(fileKey(h.session, h.file)) : null;
        const have = f ? f.contig : 0, total = h ? h.frames : 0;
        const missing = Math.max(0, total - have);
        const prioTotal = f && f.prioMode ? f.prioTotal : null;
        const prioHave = f && f.prioMode ? Math.min(f.prioNext, f.prioTotal) : null;
        return {
            ready: this.ready, error: this.error, quotaFull: !!(this.error && this.quotaFull), holter: h, have, total, missing,
            // Presión y eventos (copia prioritaria): al día cuando prioHave == prioTotal.
            prioHave, prioTotal, prioMissing: prioTotal === null ? null : Math.max(0, prioTotal - prioHave),
            // ~1 trama de ECG por segundo de registro: la diferencia es el atraso aproximado.
            behindMin: Math.round(missing / 60),
            pct: total > 0 ? Math.min(100, Math.floor(100 * have / total)) : null,
            rateBps: Math.round(this.rate),
            etaMin: this.rate > 0 ? Math.ceil(missing * FRAME / this.rate / 60) : null,
        };
    }

    _emit() { try { this.onChange(this.status()); } catch (e) { /* la vista no debe romper el motor */ } }

    // Archivo .BIN idéntico al de la tarjeta (tramas 0..contig-1), para python/read_holter.py.
    async exportBin(key) {
        const f = this.files.get(key);
        if (!f || f.contig === 0) return null;
        const parts = [];
        for (let a = 0; a < f.contig; a += 2000) {
            const bufs = await this.store.getFrameRange(key, a, Math.min(f.contig, a + 2000));
            bufs.forEach((b) => parts.push(new Uint8Array(b)));
        }
        return parts;
    }

    async deleteFile(key) {
        // Un guardado en curso podría volver a escribir el registro del archivo con el contiguo viejo.
        while (this.busy) await new Promise((r) => setTimeout(r, 20));
        await this.store.deleteFile(key);
        this.files.delete(key);
        this.procs.delete(key);
        this.pprocs.delete(key);
        this.prioPend.delete(key);
        this.progress.delete(key);
        // Si es la sesión que el Holter graba ahora, se vuelve a pedir desde cero de inmediato (sin esperar
        // a que la copia se declare atascada).
        const h = this.holter;
        if (h && fileKey(h.session, h.file) === key) {
            const f = this._file(h.session, h.file);
            f.total = h.frames;
            if (h.prio !== null) { f.prioMode = true; f.prioTotal = h.prio; }
            this._request(f);
        }
        this._emit();
    }
}

return {
    FRAME, T, FLAG, NO_DATA, crc16, frameOk, frameInfo, parseHeader, parseEvents, ecgSamples, ecgSamplesMarked, prsSamples,
    ECG_CODE_MASK, ECG_RMARK, ECG_LEADOFF, MCU_ECG, MCU_R_OFFSET, McuEcgReplica,
    parseClose, fmtTime, describeEvent, resetCauseText, nibpResultText, EVT_KIND, Biquad, ecgDisplayChain, filtfilt, QrsDetector, median,
    oscillometric, analyzeCycle, FileProcessor, Store, SyncEngine, fileKey, WS_MAGIC, WS_VERSION, WS_HDR, RANK_NONE,
};
}));
