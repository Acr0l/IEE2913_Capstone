// Prueba de data/holter_db.js en Node: formato de la SD, procesamiento local (FC por minuto y
// estimación oscilométrica) y motor de sincronización sobre una IndexedDB simulada (fake-indexeddb).
//   node test/test_holter_db.js            (necesita `npm i fake-indexeddb` aquí o en el directorio padre)
// Arma un archivo .BIN sintético con el MISMO formato del Holter (sd_format.h): encabezado v3, ECG a 250 Hz
// con FC conocida (72 lpm el primer minuto, 96 el segundo), un ciclo de presión con envolvente conocida y
// eventos. Comprueba que el navegador lo reconstruye byte a byte aunque las tramas lleguen desordenadas.
const path = require('path');
const H = require(path.resolve(__dirname, '../data/holter_db.js'));

let fails = 0;
const check = (c, m) => { if (!c) { console.log('  FALLA: ' + m); fails++; } else console.log('  ok: ' + m); };

const { frames, T0, series, MAP, W_HI, W_LO, w32 } = require('./synth_bin.js');

(async () => {
    console.log('- formato');
    check(frames.every(H.frameOk), 'todas las tramas sintéticas pasan el CRC del lector');
    const h = H.parseHeader(frames[0]);
    check(h.version === 3 && h.sessionId === T0 && Math.abs(h.prsMvPerMmhg - 8.3333) < 1e-6 && h.prsZeroMv === 190.8,
          'encabezado v3 con la calibración de presión');
    const bad = frames[5].slice(); bad[200] ^= 1;
    check(!H.frameOk(bad), 'un bit cambiado invalida la trama');
    check(H.fmtTime(T0) === '21:00:00', 'la hora se muestra como hora local del Holter');

    console.log('- procesamiento local: FC por minuto (Pan-Tompkins sobre el ECG crudo)');
    const fp = new H.FileProcessor(null);
    const mins = [];
    let cyc = null;
    const evs = [];
    frames.forEach((f, n) => { const r = fp.processFrame(n, f); mins.push(...r.minutes); evs.push(...r.events); if (r.cycle) cyc = r.cycle; });
    check(mins.length === 2, `dos minutos completos (${mins.length})`);
    check(Math.abs(mins[0].hrMed - 72) <= 1.5, `minuto 1: FC ${mins[0].hrMed.toFixed(1)} ≈ 72 lpm`);
    check(Math.abs(mins[1].hrMed - 96) <= 2, `minuto 2: FC ${mins[1].hrMed.toFixed(1)} ≈ 96 lpm`);
    check(mins[0].beats >= 66 && mins[0].beats <= 72, `latidos del minuto 1: ${mins[0].beats} (esperado ~70)`);
    const part = fp.partial();
    check(part && part.partial && part.frames.length === 10, 'el minuto en curso se puede mostrar parcial');
    check(evs.length === 2 && evs[0].kind === 3 && H.describeEvent(evs[0]).includes('93.0 / 122.0 / 76.0'),
          'eventos: resultado NIBP del Holter');

    console.log('- procesamiento local: ciclo de presión (mismo método que el Holter)');
    check(cyc && cyc.n === series.dc.length, `el ciclo reúne todas sus tramas (${cyc && cyc.n} muestras)`);
    const an = H.analyzeCycle(series.dc, series.ac, h);
    const expS = MAP + W_HI * Math.sqrt(Math.log(1 / 0.70)), expD = MAP - W_LO * Math.sqrt(Math.log(1 / 0.65));
    check(Math.abs(an.zeroMv - 190.8) < 1, `cero del ciclo ${an.zeroMv.toFixed(1)} mV`);
    check(Math.abs(an.peakMmhg - 180) < 3, `presión máxima ${an.peakMmhg.toFixed(1)} mmHg`);
    check(Math.abs(an.rate - 3.0) < 0.15, `tasa de desinflado ${an.rate.toFixed(2)} mmHg/s`);
    check(an.est.status === 'ok', `estimación local válida (${an.est.status})`);
    check(Math.abs(an.est.map - MAP) <= 3, `PAM local ${an.est.map.toFixed(1)} ≈ ${MAP}`);
    check(Math.abs(an.est.sbp - expS) <= 4, `PAS local ${an.est.sbp.toFixed(1)} ≈ ${expS.toFixed(1)}`);
    check(Math.abs(an.est.dbp - expD) <= 4, `PAD local ${an.est.dbp.toFixed(1)} ≈ ${expD.toFixed(1)}`);

    console.log('- motor de sincronización (IndexedDB simulada)');
    const fakeIDB = require(require.resolve('fake-indexeddb', { paths: [__dirname, process.cwd()] }));
    global.IDBKeyRange = require(require.resolve('fake-indexeddb/lib/FDBKeyRange', { paths: [__dirname, process.cwd()] }));
    const store = await new H.Store(fakeIDB.indexedDB || fakeIDB.default || fakeIDB).open();
    const posts = [];
    let now = 0;
    const eng = await new H.SyncEngine({ store, post: async (u, b) => { posts.push(b); return { ok: true }; }, now: () => now }).init();
    const total = frames.length;
    const tel = (extra) => Object.assign({ sd_session: T0, sd_file: 0, sd_frames: total, sync: { target: false } }, extra);
    eng.onTelemetry(tel());
    check(posts.length === 1 && posts[0].from === 0 && posts[0].session === T0, 'pide el histórico desde la trama 0');
    now += 1000; eng.onTelemetry(tel());
    check(posts.length === 1, 'no repite el pedido de inmediato');
    const ws = (n, rank = 0xFFFFFFFF) => { const m = new Uint8Array(15 + 512); m[0] = 0x53; m[1] = 2; w32(m, 2, T0); m[6] = 0; w32(m, 7, n); w32(m, 11, rank); m.set(frames[n], 15); return m.buffer; };
    // Llegan 0..59, se pierden 60..64, llegan 65..79 (fuera de orden), y una trama corrupta.
    for (let n = 0; n < 60; n++) eng.onBinary(ws(n));
    for (let n = 79; n >= 65; n--) eng.onBinary(ws(n));
    const corrupt = new Uint8Array(ws(60)); corrupt[300] ^= 4;
    check(!eng.onBinary(corrupt.buffer), 'una trama con CRC inválido se rechaza');
    await eng.flush();
    let st = eng.status();
    check(st.have === 60 && st.total === total, `contiguo = 60 de ${total} (las 65..79 se guardan pero no cuentan)`);
    now += 20000; eng.onTelemetry(tel({ sync: { target: true, session: T0, file: 0, next: 80, active: false } }));
    check(posts.length === 2 && posts[1].from === 60, 'sin tramas nuevas: vuelve a pedir desde la primera faltante (60)');
    for (let n = 60; n < total; n++) eng.onBinary(ws(n));
    await eng.flush();
    st = eng.status();
    check(st.have === total && st.missing === 0 && st.pct === 100, 'histórico completo');
    const key = H.fileKey(T0, 0);
    const mins2 = await store.getAll('minutes', key);
    check(mins2.filter((m) => !m.partial).length === 2 && Math.abs(mins2[0].hrMed - 72) <= 1.5, 'resumen por minuto guardado en la base');
    const cycles = await store.getAll('cycles', key);
    check(cycles.length === 1 && cycles[0].n === series.dc.length, 'ciclo de presión guardado en la base');
    const evdb = await store.getAll('events', key);
    check(evdb.length === 2, 'eventos guardados en la base');
    const parts = await eng.exportBin(key);
    const flat = Buffer.concat(parts.map((p) => Buffer.from(p)));
    const orig = Buffer.concat(frames.map((f) => Buffer.from(f)));
    check(flat.equals(orig), `el .BIN exportado es idéntico al de la tarjeta (${flat.length} B)`);

    // Recarga de la página: un motor nuevo sobre la misma base retoma sin duplicar.
    const eng2 = await new H.SyncEngine({ store, post: async (u, b) => { posts.push(b); }, now: () => now }).init();
    eng2.onTelemetry(tel({ sd_frames: total + 5 }));
    check(posts[posts.length - 1].from === total, 'tras recargar pide solo lo nuevo');

    await eng.deleteFile(key);
    check((await store.listFiles()).length === 0 && (await store.getAll('minutes', key)).length === 0, 'borrar la sesión local');

    console.log('- copia prioritaria: presión y eventos antes que el ECG');
    const prio = frames.map((f, n) => ((f[1] >> 4) !== 2 ? n : -1)).filter((n) => n >= 0);   // no-ECG en orden
    posts.length = 0;
    now += 60000;
    const eng3 = await new H.SyncEngine({ store, post: async (u, b) => { posts.push(b); }, now: () => now }).init();
    const telp = (extra) => tel(Object.assign({ sd_prio: prio.length, sd_prio_over: false }, extra));
    eng3.onTelemetry(telp());
    check(posts.length === 1 && posts[0].from === 0 && posts[0].prio === 0, 'pide desde la trama 0 y desde el rango prioritario 0');
    // Llegan las prioritarias (con un par desordenado), y NADA del ECG.
    eng3.onBinary(ws(prio[0], 0));
    eng3.onBinary(ws(prio[2], 2));
    eng3.onBinary(ws(prio[1], 1));
    for (let r = 3; r < prio.length; r++) eng3.onBinary(ws(prio[r], r));
    await eng3.flush();
    st = eng3.status();
    const cyc3 = await store.getAll('cycles', key);
    const ev3 = await store.getAll('events', key);
    check(st.prioMissing === 0 && st.prioHave === prio.length, `presión y eventos al día (${st.prioHave}/${st.prioTotal}) aunque el ECG no llegó`);
    check(st.have === 1 && st.missing === total - 1, 'del ECG solo está el encabezado');
    check(cyc3.length === 1 && cyc3[0].n === series.dc.length, 'el ciclo de presión está completo antes que el ECG');
    check(ev3.length === 2, 'los eventos están antes que el ECG');
    now += 20000; eng3.onTelemetry(telp({ sync: { target: true, session: T0, file: 0, next: 0, pnext: prio.length, active: false } }));
    check(posts.length === 2 && posts[1].prio === prio.length && posts[1].from === 1, 'después pide el ECG desde la primera faltante');
    for (let n = 1; n < total; n++) eng3.onBinary(ws(n));
    await eng3.flush();
    st = eng3.status();
    check(st.have === total && st.missing === 0, 'ECG completo');
    const cyc4 = await store.getAll('cycles', key);
    check(cyc4.length === 1 && cyc4[0].n === series.dc.length && (await store.getAll('events', key)).length === 2,
          'el paso del ECG no duplica ni pisa ciclos y eventos');
    const mins4 = await store.getAll('minutes', key);
    check(mins4.filter((m) => !m.partial).length === 2 && Math.abs(mins4[1].hrMed - 96) <= 2, 'FC por minuto igual que en el camino en orden');
    check(mins4[0].idxs.length === mins4[0].frames.length && mins4[0].idxs[1] - mins4[0].idxs[0] === 250, 'cada minuto guarda el índice de muestra de sus tramas');
    const flat3 = Buffer.concat((await eng3.exportBin(key)).map((p) => Buffer.from(p)));
    check(flat3.equals(orig), 'el .BIN exportado sigue idéntico');

    // ---- Copia con el Holter grabando: el archivo sigue creciendo mientras se copia ----
    const allF = frames.slice();
    const reseal = (f) => { const c = H.crc16(f, 510); f[510] = c & 255; f[511] = c >> 8; return f; };
    let ecgK = 130;   // el sintético tiene 130 s de ECG: lo nuevo sigue desde ahí
    const newEcg = () => { const f = new Uint8Array(frames[1]); w32(f, 2, T0 + ecgK); w32(f, 6, 250 * ecgK); ecgK++; allF.push(reseal(f)); return allF.length - 1; };
    const prsSrc = frames.findIndex((f) => (f[1] >> 4) === 3);
    const newPrs = () => { const f = new Uint8Array(frames[prsSrc]); w32(f, 2, T0 + ecgK + 600); w32(f, 6, 250 * (ecgK + 600)); allF.push(reseal(f)); return allF.length - 1; };
    const wsA = (n, rank = 0xFFFFFFFF) => { const m = new Uint8Array(15 + 512); m[0] = 0x53; m[1] = 2; w32(m, 2, T0); m[6] = 0; w32(m, 7, n); w32(m, 11, rank); m.set(allF[n], 15); return m.buffer; };
    const prioAll = [...prio];
    const telLive = (next, pnext) => telp({ sd_frames: allF.length, sd_prio: prioAll.length,
        sync: { target: true, session: T0, file: 0, next, pnext, active: true } });

    console.log('- hueco con el Holter grabando');
    posts.length = 0;
    eng3.onTelemetry(telLive(allF.length, prioAll.length));
    // 20 s de grabación en vivo: se pierde la trama de ECG del segundo 3 y la de presión nueva (rango P);
    // el resto sigue llegando, así que "llegan tramas" pero la copia en orden no avanza.
    let lostEcg = null, lostRank = null;
    for (let sec = 0; sec < 20; sec++) {
        now += 1000;
        const n = newEcg();
        if (sec === 3) lostEcg = n; else eng3.onBinary(wsA(n));
        if (sec === 5 || sec === 6) {
            const pn = newPrs(); prioAll.push(pn); const r = prioAll.length - 1;
            if (sec === 5) lostRank = r; else eng3.onBinary(wsA(pn, r));
        }
        await eng3.flush();
        eng3.onTelemetry(telLive(allF.length, prioAll.length));   // el Nodo cree que entregó todo
    }
    st = eng3.status();
    check(st.have === lostEcg && st.prioHave === lostRank, `contiguo detenido en el hueco (trama ${st.have}, rango ${st.prioHave})`);
    check(posts.length >= 1 && posts[0].from === lostEcg && posts[0].prio === lostRank,
          `aunque lleguen tramas nuevas, a los 12 s sin avance vuelve a pedir desde el hueco (${JSON.stringify(posts[0])})`);
    // El Nodo reenvía desde ahí hacia adelante (el protocolo no pide rangos sueltos).
    for (let r = lostRank; r < prioAll.length; r++) eng3.onBinary(wsA(prioAll[r], r));
    for (let n = lostEcg; n < allF.length; n++) eng3.onBinary(wsA(n));
    await eng3.flush();
    st = eng3.status();
    check(st.have === allF.length && st.prioHave === prioAll.length && st.missing === 0, 'hueco reparado: ECG y presión completos');
    check((await store.getAll('cycles', key)).length === 2, 'el ciclo de presión del hueco quedó procesado');
    const flatA = Buffer.concat((await eng3.exportBin(key)).map((p) => Buffer.from(p)));
    check(flatA.equals(Buffer.concat(allF.map((f) => Buffer.from(f)))), 'el .BIN exportado es idéntico a la tarjeta');

    console.log('- borrado de la sesión en curso');
    posts.length = 0;
    await eng3.deleteFile(key);
    check(posts.length === 1 && posts[0].from === 0 && posts[0].prio === 0, 'borrar la sesión en vivo vuelve a pedir desde cero de inmediato');
    // Ese pedido se pierde: el Nodo sigue mandando solo lo nuevo durante 15 s.
    for (let sec = 0; sec < 15; sec++) {
        now += 1000;
        eng3.onBinary(wsA(newEcg()));
        await eng3.flush();
        eng3.onTelemetry(telLive(allF.length, prioAll.length));
    }
    st = eng3.status();
    check(st.have === 0 && posts.length === 2 && posts[1].from === 0 && posts[1].prio === 0,
          'la copia en 0 sin avanzar se declara atascada y se vuelve a pedir desde cero');
    for (let r = 0; r < prioAll.length; r++) eng3.onBinary(wsA(prioAll[r], r));
    for (let n = 0; n < allF.length; n++) if (!prioAll.includes(n)) eng3.onBinary(wsA(n));
    await eng3.flush();
    st = eng3.status();
    check(st.have === allF.length && st.prioHave === prioAll.length, 'la sesión vuelve a estar completa');
    const flatB = Buffer.concat((await eng3.exportBin(key)).map((p) => Buffer.from(p)));
    check(flatB.equals(Buffer.concat(allF.map((f) => Buffer.from(f)))), 'y el .BIN exportado es idéntico a la tarjeta');
    check((await store.getAll('cycles', key)).length === 2 && (await store.getAll('events', key)).length === 2, 'sin ciclos ni eventos duplicados');

    console.log('- con la presión copiándose, que el ECG esté quieto no cuenta como atasco');
    // Base nueva (otro navegador): lo prioritario llega de a una trama por segundo durante 16 s y el ECG no se mueve.
    const FDBFactory = require(require.resolve('fake-indexeddb/lib/FDBFactory', { paths: [__dirname, process.cwd()] }));
    const store6 = await new H.Store(new FDBFactory()).open();
    const eng6 = await new H.SyncEngine({ store: store6, post: async (u, b) => { posts.push(b); }, now: () => now }).init();
    posts.length = 0;
    eng6.onTelemetry(telLive(0, 0));
    const P = Math.min(16, prioAll.length);
    // El Nodo ya tiene el pedido (target) y va al día con lo que el navegador tiene: next = 1 (el encabezado).
    for (let r = 0; r < P; r++) { now += 1000; eng6.onBinary(wsA(prioAll[r], r)); await eng6.flush(); eng6.onTelemetry(telLive(1, r + 1)); }
    check(P >= 13 && posts.length === 0, `mientras avanza lo prioritario (${P} s sin ECG) no repite el pedido`);
    now += 13000; eng6.onTelemetry(telLive(1, P));
    check(posts.length === 1 && posts[0].from === 1 && posts[0].prio === P, 'si después nada avanza, sí lo repite');

    console.log('- causa de reinicio en el evento «sesión interrumpida»');
    check(/corte de alimentación/.test(H.describeEvent({ kind: 17, code: 1, v: [1, 0, 0] })), 'alimentación');
    check(/watchdog: ECG, SD sin actividad/.test(H.describeEvent({ kind: 17, code: 1, v: [3, 5, 0] })), 'watchdog con dos hilos');
    check(/assert en hilo de presión/.test(H.describeEvent({ kind: 17, code: 1, v: [4, (4 << 3) | 2, 0] })), 'error fatal');
    check(H.describeEvent({ kind: 17, code: 1, v: [0, 0, 0] }) === 'La sesión anterior fue interrumpida', 'firmware anterior: sin causa');

    console.log('- almacenamiento del navegador lleno');
    {
        let full = true;
        const quotaStore = {
            async listFiles() { return []; }, async putFile() {}, async getAll() { return []; }, async getFrameRange() { return []; },
            async getFrame() { return undefined; }, async putDerived() {},
            async putFrames(key, list, contig) {
                if (full) { const e = new Error('The quota has been exceeded.'); e.name = 'QuotaExceededError'; throw e; }
                return contig + list.length;
            },
        };
        const engQ = await new H.SyncEngine({ store: quotaStore, post: async () => ({ ok: true }) }).init();
        engQ.onBinary(wsA(0, 0xFFFFFFFF)); await engQ.flush();
        check(engQ.status().quotaFull === true && !!engQ.status().error, 'el error de cuota queda a la vista (no se copia "para siempre" en silencio)');
        full = false;
        engQ.onBinary(wsA(0, 0xFFFFFFFF)); await engQ.flush();
        check(engQ.status().error === null && engQ.status().quotaFull === false, 'con espacio de nuevo, el error se borra solo');
    }

    console.log(fails ? `holter_db: ${fails} FALLAS` : 'holter_db: OK');
    process.exit(fails ? 1 : 0);
})().catch((e) => { console.error(e); process.exit(1); });
