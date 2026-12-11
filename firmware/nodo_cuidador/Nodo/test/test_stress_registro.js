// Prueba de CARGA del registro de la sesión: ¿el dashboard sigue fluido con una sesión larga copiada?
// Arma una sesión sintética de HORAS (por defecto 24 h: ~86 400 tramas de ECG, un ciclo de presión cada 30 min y
// eventos), la copia al navegador por el motor real (holter_db.js) y mide el tiempo de CPU del hilo principal
// del navegador en lo que corre periódicamente (guardar y procesar lo que llega, redibujar el registro cada 4 s).
// El almacén es una IndexedDB en memoria con clonado estructurado (lo que cuesta deserializar una lectura de
// IndexedDB en el hilo principal), no fake-indexeddb, que es demasiado lenta para 24 h.
//   node test/test_stress_registro.js [horas]      (necesita `npm i jsdom fake-indexeddb`)
// Criterio: ningún trabajo periódico bloquea el hilo principal más de ~250 ms en un PC (en un teléfono, ~4x).
const path = require('path');
const fs = require('fs');
const req = (m) => require(require.resolve(m, { paths: [__dirname, process.cwd()] }));
const { JSDOM } = req('jsdom');
const fakeIDB = req('fake-indexeddb');
const FDBKeyRange = req('fake-indexeddb/lib/FDBKeyRange');
const H = require(path.resolve(__dirname, '../data/holter_db.js'));
const DATA = path.resolve(__dirname, '../data');

const HOURS = Number(process.argv[2]) || 24;
const BUDGET_MS = 250;
let fails = 0;
const check = (c, m) => { if (!c) { console.log('  FALLA: ' + m); fails++; } else console.log('  ok: ' + m); };
const now = () => Number(process.hrtime.bigint() / 1000n) / 1000;

// ---------------- sesión sintética (formato sd_format.h) ----------------
const w16 = (u8, o, v) => { u8[o] = v & 255; u8[o + 1] = (v >> 8) & 255; };
const w32 = (u8, o, v) => { w16(u8, o, v & 0xFFFF); w16(u8, o + 2, (v >>> 16) & 0xFFFF); };
function finish(f, type, flags, t, idx) {
    f[0] = 0xA5; f[1] = (type << 4) | flags; w32(f, 2, t); w32(f, 6, idx); w16(f, 510, H.crc16(f, 510)); return f;
}
const T0 = Math.floor(Date.UTC(2026, 9, 25, 8, 0, 0) / 1000);
function header() {
    const f = new Uint8Array(512), p = 10;
    'HOLTER'.split('').forEach((c, i) => { f[p + i] = c.charCodeAt(0); });
    f[p + 6] = 3; w32(f, p + 16, T0); w32(f, p + 20, T0); f[p + 24] = 1; w16(f, p + 26, 250); f[p + 28] = 14;
    w32(f, p + 30, 219726); w16(f, p + 34, 250); f[p + 48] = 2; f[p + 49] = 2; w16(f, p + 56, 50);
    w32(f, p + 60, 19080); w32(f, p + 64, 83333); w16(f, p + 68, 5430); w16(f, p + 70, 2651);
    return finish(f, 1, 0, T0, 0);
}
// ECG a 72 lpm con ruido (una plantilla de un latido repetida: el costo está en el procesamiento, no en la forma).
const BEAT = (() => {
    const n = Math.round(250 * 60 / 72), b = new Uint16Array(n);
    for (let i = 0; i < n; i++) {
        const ph = i / 250, g = (c, s, a) => a * Math.exp(-0.5 * ((ph - c) / s) ** 2);
        b[i] = Math.round(7000 + g(0.20, 0.010, 900) - g(0.18, 0.008, 120) - g(0.225, 0.008, 150) + g(0.45, 0.04, 180));
    }
    return b;
})();
let seed = 3;
const rnd = () => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff; };
function ecgFrame(k) {
    const f = new Uint8Array(512);
    for (let i = 0; i < 250; i++) { const s = 250 * k + i; w16(f, 10 + 2 * i, BEAT[s % BEAT.length] + ((rnd() * 12) | 0)); }
    return finish(f, 2, 0, T0 + k, 250 * k);
}
function prsFrames(k) {     // ~90 s de ciclo = 4 500 pares = 38 tramas
    const out = [];
    for (let a = 0; a < 4500; a += 120) {
        const n = Math.min(120, 4500 - a), f = new Uint8Array(512);
        w16(f, 10, n);
        for (let i = 0; i < n; i++) {
            const t = (a + i) / 50, p = t < 10 ? 18 * t : Math.max(0, 180 - 3 * (t - 15));
            w16(f, 12 + 4 * i, Math.round((190.8 + p * 8.3333) / 0.219726)); w16(f, 14 + 4 * i, 5898 + Math.round(300 * Math.sin(7.5 * t)));
        }
        out.push(finish(f, 3, 0, T0 + k + Math.floor(a / 50), 250 * k + 5 * a));
    }
    return out;
}
function evtFrame(k, n) {
    const f = new Uint8Array(512);
    f[10] = n;
    for (let i = 0; i < n; i++) {
        const r = 11 + 12 * i; w32(f, r, T0 + k + i); f[r + 4] = i % 2 ? 3 : 14; f[r + 5] = 0;
        w16(f, r + 6, 930); w16(f, r + 8, 1220); w16(f, r + 10, 760);
    }
    return finish(f, 4, 0, T0 + k, 0);
}
console.log(`- sesión sintética de ${HOURS} h`);
let t = now();
const frames = [header()];
const prio = [0];
const ECG_S = HOURS * 3600;
for (let k = 0; k < ECG_S; k++) {
    frames.push(ecgFrame(k));
    if (k > 0 && k % 1800 === 60) prsFrames(k).forEach((f) => { prio.push(frames.length); frames.push(f); });
    if (k > 0 && k % 600 === 0) { prio.push(frames.length); frames.push(evtFrame(k, 6)); }
}
console.log(`  ${frames.length} tramas (${(frames.length * 512 / 1e6).toFixed(0)} MB), ${prio.length} prioritarias, armadas en ${((now() - t) / 1000).toFixed(1)} s`);

// ---------------- IndexedDB en memoria (misma interfaz que H.Store) ----------------
const clone = (v) => structuredClone(v);
class MemStore {
    constructor() { this.s = { files: new Map(), frames: new Map(), minutes: new Map(), events: new Map(), cycles: new Map() }; }
    async open() { return this; }
    async getFile(k) { return clone(this.s.files.get(k)); }
    async putFile(r) { this.s.files.set(r.key, clone(r)); }
    async listFiles() { return [...this.s.files.values()].map(clone); }
    _fk(k, n) { return k + '|' + n; }
    async putFrames(key, list, contig) {
        list.forEach((f) => this.s.frames.set(this._fk(key, f.n), f.buf.slice(0)));
        let c = contig; while (this.s.frames.has(this._fk(key, c))) c++;
        return c;
    }
    async getFrame(key, n) { const b = this.s.frames.get(this._fk(key, n)); return b ? b.slice(0) : undefined; }
    async getFrames(key, list) { return list.map((n) => { const b = this.s.frames.get(this._fk(key, n)); return b ? b.slice(0) : undefined; }); }
    async getFrameRange(key, a, b) { const out = []; for (let n = a; n < b; n++) { const x = this.s.frames.get(this._fk(key, n)); if (x) out.push(x.slice(0)); } return out; }
    _put(st, rec, id) { this.s[st].set(id, clone(rec)); }
    async putDerived(key, res) {
        res.minutes.forEach((m) => this._put('minutes', Object.assign({ key }, m), `${key}|${String(m.minute).padStart(12, '0')}`));
        res.events.forEach((e) => this._put('events', Object.assign({ key }, e), `${key}|${String(e.frame).padStart(10, '0')}|${String(e.i).padStart(3, '0')}`));
        res.cycles.forEach((c) => this._put('cycles', Object.assign({ key }, c), `${key}|${String(c.first).padStart(10, '0')}`));
    }
    _range(st, key, fromId) {
        const ids = [...this.s[st].keys()].filter((id) => id.startsWith(key + '|') && (fromId === undefined || id >= fromId)).sort();
        return ids.map((id) => clone(this.s[st].get(id)));
    }
    async getAll(st, key) { return this._range(st, key); }
    // Lectura incremental (si el motor la ofrece): desde una clave del store, inclusive.
    async getAllFrom(st, key, lower) {
        const pad = st === 'minutes' ? `${key}|${String(lower[0]).padStart(12, '0')}`
            : st === 'events' ? `${key}|${String(lower[0]).padStart(10, '0')}|${String(lower[1] || 0).padStart(3, '0')}`
                : `${key}|${String(lower[0]).padStart(10, '0')}`;
        return this._range(st, key, pad);
    }
    async deleteFile() {}
}

(async () => {
    // ---------------- 1) copia: guardar y procesar lo que llega ----------------
    console.log('- copia al navegador (lo que corre cada 0,5 s mientras llegan tramas)');
    const eng = new H.SyncEngine({ store: new MemStore(), post: async () => ({ ok: true }) });
    await eng.init();
    const tel = (o) => eng.onTelemetry(Object.assign({ sd_session: T0, sd_file: 0, sd_frames: frames.length, sd_prio: prio.length,
        sd_prio_over: false, sync: { target: true, session: T0, file: 0, next: 0, pnext: 0, active: true } }, o));
    tel({});
    const wsMsg = (n, rank) => {
        const m = new Uint8Array(15 + 512); m[0] = 0x53; m[1] = 2; w32(m, 2, T0); m[6] = 0; w32(m, 7, n); w32(m, 11, rank);
        m.set(frames[n], 15); return m.buffer;
    };
    const flushTimes = [];
    const feed = async (list) => {
        for (let a = 0; a < list.length; a += 40) {   // ~5 s de BLE por guardado (el real guarda cada 0,5 s)
            list.slice(a, a + 40).forEach(([n, r]) => eng.onBinary(wsMsg(n, r)));
            clearTimeout(eng.timer); eng.timer = null;
            const t0 = now(); await eng.flush(); flushTimes.push(now() - t0);
        }
    };
    t = now();
    await feed(prio.map((n, r) => [n, r]));
    const prioSet = new Set(prio);
    const ecgList = [];
    for (let n = 1; n < frames.length; n++) if (!prioSet.has(n)) ecgList.push([n, 0xFFFFFFFF]);
    await feed(ecgList);
    const total = now() - t;
    flushTimes.sort((a, b) => a - b);
    const p99 = flushTimes[Math.floor(flushTimes.length * 0.99)], mx = flushTimes[flushTimes.length - 1];
    console.log(`  ${frames.length} tramas en ${(total / 1000).toFixed(1)} s de CPU (${(total / frames.length).toFixed(3)} ms/trama); ` +
                `guardado: p99 ${p99.toFixed(0)} ms, máx ${mx.toFixed(0)} ms`);
    const st = eng.status();
    check(st.missing === 0 && st.prioMissing === 0, 'copia completa');
    check(p99 < BUDGET_MS, `cada guardado periódico corre en < ${BUDGET_MS} ms (p99 ${p99.toFixed(0)} ms)`);

    // ---------------- 2) registro: redibujo periódico con la sesión entera ----------------
    console.log('- registro de la sesión (se redibuja cada 4 s mientras se copia)');
    const html = fs.readFileSync(path.join(DATA, 'index.html'), 'utf8').replace(/<script src="\/[a-z_]+\.js"><\/script>/g, '');
    const dom = new JSDOM(html, { runScripts: 'outside-only', pretendToBeVisual: true, url: 'http://192.168.4.1/' });
    const w = dom.window;
    w.indexedDB = fakeIDB.indexedDB || fakeIDB; w.IDBKeyRange = FDBKeyRange;
    w.WebSocket = class { close() {} };
    w.HTMLDialogElement.prototype.showModal = function () {}; w.HTMLDialogElement.prototype.close = function () {};
    w.Element.prototype.scrollIntoView = function () {};
    w.HTMLCanvasElement.prototype.getContext = () => new Proxy({}, { get: (o, k) => (k === 'canvas' ? {} : () => {}), set: () => true });
    w.HTMLCanvasElement.prototype.getBoundingClientRect = () => ({ left: 0, top: 0, width: 1200, height: 280, right: 1200, bottom: 280 });
    w.fetch = async () => ({ ok: true, status: 200, json: async () => ({ alarms: [] }) });
    ['holter_db.js', 'app.js', 'record.js'].forEach((f) => w.eval(fs.readFileSync(path.join(DATA, f), 'utf8')));
    w.holterSync = eng;
    const R = w.holterRecord;
    const times = [];
    for (let i = 0; i < 4; i++) { const t0 = now(); await R.render(); times.push(now() - t0); }
    const data = R.state().data;
    check(data && data.minutes.length >= HOURS * 60 - 1 && data.cycles.length >= HOURS * 2 - 1,
          `registro con ${data ? data.minutes.length : 0} minutos y ${data ? data.cycles.length : 0} ciclos`);
    console.log(`  redibujo: primero ${times[0].toFixed(0)} ms, siguientes ${times.slice(1).map((x) => x.toFixed(0)).join(' / ')} ms`);
    const steady = Math.max(...times.slice(1));
    check(steady < BUDGET_MS, `el redibujo periódico con ${HOURS} h copiadas corre en < ${BUDGET_MS} ms (${steady.toFixed(0)} ms)`);

    // Ventana de ECG de 5 min siguiendo lo último copiado (el caso más pesado del visor).
    const sel = w.document.getElementById('ecg-win');
    sel.value = '300'; sel.dispatchEvent(new w.Event('change'));
    await new Promise((r) => setTimeout(r, 50));
    while (R.state().ecgBuf === null || R.state().ecgBuf.tb - R.state().ecgBuf.ta < 300) await new Promise((r) => setTimeout(r, 20));
    const t5 = now(); await R.render(); await new Promise((r) => setTimeout(r, 0));
    const tEcg = now() - t5;
    console.log(`  redibujo con la ventana de ECG de 5 min: ${tEcg.toFixed(0)} ms`);
    check(tEcg < 2 * BUDGET_MS, `ventana de ECG de 5 min en < ${2 * BUDGET_MS} ms (${tEcg.toFixed(0)} ms)`);

    // Sesión en curso: llega 1 min más de ECG entre redibujos con la ventana de 5 min siguiendo lo último (recarga y
    // refiltrado del tramo: lo que se repite cada 4 s mientras el cuidador mira el ECG de una sesión que se copia).
    const extra = [];
    const base = frames.length;
    for (let k = 0; k < 60; k++) { frames.push(ecgFrame(ECG_S + k)); extra.push([base + k, 0xFFFFFFFF]); }
    tel({ sd_frames: frames.length });
    await feed(extra);
    const tl = now(); await R.render();
    // data puede quedar en null un instante mientras la vista recarga: se espera a que estén los dos.
    while (!R.state().ecgBuf || !R.state().data || R.state().ecgBuf.ecgEnd < R.state().data.ecgEnd) {
        await new Promise((r) => setTimeout(r, 5));
    }
    const tLive = now() - tl;
    console.log(`  redibujo + recarga del ECG (5 min, siguiendo lo último) al llegar datos nuevos: ${tLive.toFixed(0)} ms`);
    check(tLive < 2 * BUDGET_MS, `recarga del ECG al llegar datos nuevos en < ${2 * BUDGET_MS} ms (${tLive.toFixed(0)} ms)`);

    console.log(fails ? `registro (carga): ${fails} FALLA(S)` : 'registro (carga): OK');
    process.exit(fails ? 1 : 0);
})().catch((e) => { console.error(e); process.exit(1); });
