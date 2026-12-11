// Prueba del registro de la sesión en el dashboard real (index.html + holter_db.js + app.js + record.js) en
// jsdom, con IndexedDB simulada (fake-indexeddb), WebSocket y fetch simulados. Recorre el camino del cuidador:
// el Nodo anuncia el archivo de la SD -> el navegador pide (POST /api/sync, con el rango prioritario) -> llegan
// PRIMERO la presión y los eventos (copia prioritaria) -> el registro ya muestra el ciclo y los eventos sin ECG
// -> llega el ECG -> resumen por minuto, ECG navegable, ciclo con Holter y local -> aviso al detener con copia pendiente.
//   node test/test_record_ui.js     (necesita `npm i jsdom fake-indexeddb` aquí o en el directorio padre)
const path = require('path');
const fs = require('fs');
const req = (m) => require(require.resolve(m, { paths: [__dirname, process.cwd()] }));
const { JSDOM } = req('jsdom');
const fakeIDB = req('fake-indexeddb');
const FDBKeyRange = req('fake-indexeddb/lib/FDBKeyRange');
const { frames, T0, w32 } = require('./synth_bin.js');
const DATA = path.resolve(__dirname, '../data');

let fails = 0;
const check = (c, m) => { if (!c) { console.log('  FALLA: ' + m); fails++; } else console.log('  ok: ' + m); };
const tick = (ms = 30) => new Promise((r) => setTimeout(r, ms));
async function until(fn, ms = 4000) { const t = Date.now(); while (Date.now() - t < ms) { if (fn()) return true; await tick(40); } return false; }

(async () => {
    const html = fs.readFileSync(path.join(DATA, 'index.html'), 'utf8').replace(/<script src="\/[a-z_]+\.js"><\/script>/g, '');
    const dom = new JSDOM(html, { runScripts: 'outside-only', pretendToBeVisual: true, url: 'http://192.168.4.1/' });
    const w = dom.window;
    const d = w.document;
    const posts = [];
    const sockets = [];
    w.indexedDB = fakeIDB.indexedDB || fakeIDB;
    w.IDBKeyRange = FDBKeyRange;
    w.WebSocket = class { constructor() { sockets.push(this); setTimeout(() => this.onopen && this.onopen(), 0); } close() {} };
    w.HTMLDialogElement.prototype.showModal = function () { this.setAttribute('open', ''); };
    w.HTMLDialogElement.prototype.close = function () { this.removeAttribute('open'); };
    w.Element.prototype.scrollIntoView = function () {};
    // Contexto 2D que registra los textos dibujados (para revisar los rótulos de los gráficos).
    const drawn = [];
    w.HTMLCanvasElement.prototype.getContext = () => new Proxy({}, {
        get: (t, k) => (k === 'canvas' ? {} : (k === 'fillText' ? (s) => drawn.push(String(s)) : () => {})), set: () => true });
    w.confirm = () => true;
    // jsdom no hace layout: los gráficos se dibujan como si midieran 1000 × 280 px.
    w.HTMLCanvasElement.prototype.getBoundingClientRect = () => ({ left: 0, top: 0, width: 1000, height: 280, right: 1000, bottom: 280 });
    w.fetch = async (url, opt) => {
        const j = (o, st = 200) => ({ ok: st < 300, status: st, json: async () => o });
        if (url === '/api/alarms') return j({ alarms: [{ code: 0x12, name: 'Mala calidad de señal', editable: false },
            { code: 0x01, name: 'Taquicardia', editable: true, unit: 'lpm', min: 60, max: 250, def: 120, cur: 130 },
            { code: 0x02, name: 'Bradicardia', editable: true, unit: 'lpm', min: 20, max: 100, def: 40 }] });
        if (url === '/api/config') return j({ pin_for_stop: false });
        posts.push({ url, body: opt && opt.body ? JSON.parse(opt.body) : null });
        return j({ status: 'ok' });
    };
    ['holter_db.js', 'app.js', 'record.js'].forEach((f) => w.eval(fs.readFileSync(path.join(DATA, f), 'utf8')));
    check(await until(() => !!w.holterSync), 'el motor del registro arranca con IndexedDB');

    const total = frames.length;
    const prio = frames.map((f, n) => ((f[1] >> 4) !== 2 ? n : -1)).filter((n) => n >= 0);
    const ws = sockets[sockets.length - 1];
    const send = (o) => ws.onmessage({ data: JSON.stringify(Object.assign({
        connected: true, valid: true, session: true, time_prog: true, sd: true, sd_err: false, settling: false,
        interrupted: false, nibp_measuring: false, nibp_last_valid: false, battery: 80, hr: 72, electrode: 0,
        pump: 0, valve: 0, fault: 0, sbp: null, dbp: null, map: null, ecg: [], ecg_gap: false, cmd_seq: 0,
        cmds: [], alarms: [], sd_session: T0, sd_file: 0, sd_frames: total, sd_prio: prio.length, sd_prio_over: false,
        sync: { target: false, session: 0, file: 0, next: 0, pnext: 0, active: false, bps: 0 } }, o)) });
    const bin = (n, rank = 0xFFFFFFFF) => {
        const m = new Uint8Array(15 + 512); m[0] = 0x53; m[1] = 2; w32(m, 2, T0); m[6] = 0; w32(m, 7, n); w32(m, 11, rank);
        m.set(frames[n], 15); return m.buffer;
    };
    const R = () => w.holterRecord.state();

    console.log('- monitor en vivo');
    send({ alarms: [0x12] });
    await tick();
    const ban = d.getElementById('alarm-banner');
    check(ban.classList.contains('alarm-tech') && /AVISO/.test(d.getElementById('alarm-tag').textContent), 'alarma técnica: barra ámbar "AVISO TÉCNICO"');
    send({ alarms: [0x12, 0x01], hr: 140 });
    await tick();
    check(ban.classList.contains('alarm-phys') && /^Taquicardia/.test(d.getElementById('alarm-text').textContent),
          'con una fisiológica: barra roja y la fisiológica primero');
    check(/130/.test(d.getElementById('hr-limits').textContent) && /40/.test(d.getElementById('hr-limits').textContent), 'límites de FC (último enviado) en el recuadro');
    check(d.querySelector('.tile-hr').classList.contains('out'), 'FC 140 sobre el límite 130: recuadro marcado');
    check(/Monitoreo desde 21:00/.test(d.getElementById('hdr-session').textContent), `barra superior: "${d.getElementById('hdr-session').textContent}"`);
    check(d.getElementById('batt-bar').style.width === '80%', 'indicador de batería');
    send({ alarms: [], hr: 72 });

    console.log('- copia prioritaria: presión y eventos antes que el ECG');
    await tick();
    const sp = posts.filter((p) => p.url === '/api/sync');
    check(sp.length >= 1 && sp[0].body.session === T0 && sp[0].body.from === 0 && sp[0].body.prio === 0,
          'pide el histórico desde la trama 0 y el rango prioritario 0');
    prio.forEach((n, r) => ws.onmessage({ data: bin(n, r) }));
    await tick(700);
    send({ sync: { target: true, session: T0, file: 0, next: 1, pnext: prio.length, active: true, bps: 6000 } });
    await tick();
    check(/presión al día/.test(d.getElementById('hist-status').textContent), `panel: "${d.getElementById('hist-status').textContent}"`);
    w.holterRecord.render();
    check(await until(() => R().data && R().data.cycles.length === 1 && d.querySelectorAll('#hist-nibp-table tbody tr').length === 1),
          'el registro muestra el ciclo de presión');
    const row = d.querySelector('#hist-nibp-table tbody tr');
    check(row && /122\/76 \(93\)/.test(row.children[1].textContent), `fila con el resultado del Holter: "${row && row.textContent}"`);
    check(row && /\d+\/\d+ \(\d+\)/.test(row.children[2].textContent) && /180 mmHg|18\d mmHg/.test(row.children[3].textContent), 'estimación local y máximo del inflado');
    check(row && /^2\d,\d mmHg\/s en \d+,\d s$/.test(row.children[5].textContent), `pendiente de inflado: "${row && row.children[5].textContent}"`);
    check(row && /^DE 0,0\d · (9\d|100) % en meta$/.test(row.children[6].textContent), `estabilidad del desinflado: "${row && row.children[6].textContent}"`);
    await until(() => /régimen/.test(d.getElementById('hist-cycle-info').textContent));
    check(/desinflado en régimen [23],\d\d ± 0,\d\d mmHg\/s, (9\d|100) % en 3 ± 0,5/.test(d.getElementById('hist-cycle-info').textContent),
          `detalle con la pendiente: "${d.getElementById('hist-cycle-info').textContent.replace(/^.*inflado/, 'inflado')}"`);
    check(R().data.ecgEnd === null, 'todavía no hay ECG');
    check(d.getElementById('sync-prs-txt').textContent === 'al día', 'el estado de la copia separa presión ("al día")…');
    check(/^\d+ %$/.test(d.getElementById('sync-ecg-txt').textContent), `…del ECG ("${d.getElementById('sync-ecg-txt').textContent}")`);
    const evs = [...d.querySelectorAll('#hist-events li')].map((li) => li.textContent);
    check(evs.some((t) => /Mala calidad de señal/.test(t)) && evs.some((t) => /PAM\/PAS\/PAD/.test(t)), 'eventos con nombres de alarma del Nodo, antes del ECG');
    check(R().prsView.sel === 0 && /Holter: 122\/76 \(93\) · Local: \d+\/\d+/.test(d.getElementById('hist-cycle-info').textContent),
          'el último ciclo queda elegido y su detalle compara Holter y local');
    check(/desinflado [23],\d\d mmHg\/s/.test(d.getElementById('hist-cycle-info').textContent), 'el detalle informa la tasa de desinflado (~3 mmHg/s)');

    console.log('- aviso al detener con ECG pendiente');
    d.getElementById('session-stop-btn').click();
    const warn = d.getElementById('stop-hist-warn');
    check(!warn.classList.contains('hidden') && /faltan ~\d+ min/.test(warn.textContent), `avisa: "${warn.textContent}"`);
    d.getElementById('stop-cancel-btn').click();

    console.log('- llega el ECG');
    for (let n = 1; n < total; n++) if (!prio.includes(n)) ws.onmessage({ data: bin(n) });
    await tick(700);
    send({ sync: { target: true, session: T0, file: 0, next: total, pnext: prio.length, active: false, bps: 6000 } });
    await tick();
    check(/al día/.test(d.getElementById('hist-status').textContent), 'registro al día');
    w.holterRecord.render();
    check(await until(() => R().data && R().data.ecgEnd !== null && R().ecgBuf && R().ecgBuf.beats.length > 5), 'ECG cargado y con latidos detectados');
    const st = R();
    check(Math.abs(st.data.ecgEnd - (T0 + 130)) <= 1.5 && Math.abs(st.data.ecgStart - T0) <= 1.5, `extensión del ECG en hora (${st.data.ecgStart - T0}–${st.data.ecgEnd - T0} s)`);
    check(st.ecgView.follow && Math.abs(st.ecgView.t - (st.data.ecgEnd - 10)) < 0.01, 'por defecto muestra los últimos 10 s copiados');
    check(/FC 9\d lpm en la ventana/.test(d.getElementById('hist-ecg-time').textContent), `ventana: "${d.getElementById('hist-ecg-time').textContent}"`);
    check(st.data.minutes.filter((m) => !m.partial).length === 2, 'resumen con 2 minutos completos');

    console.log('- navegación del ECG');
    d.getElementById('ecg-first').click();
    check(Math.abs(R().ecgView.t - R().data.ecgStart) < 0.01 && !R().ecgView.follow, 'inicio del registro');
    d.getElementById('hist-ecg-next').click();
    check(Math.abs(R().ecgView.t - R().data.ecgStart - 10) < 0.01, '▶ avanza una ventana (10 s)');
    await until(() => R().ecgBuf && R().ecgBuf.ta <= R().ecgView.t);
    check(/FC 7\d lpm/.test(d.getElementById('hist-ecg-time').textContent), `primer minuto a 72 lpm: "${d.getElementById('hist-ecg-time').textContent}"`);
    d.getElementById('ecg-next-ev').click();
    check(Math.abs(R().ecgView.t + 5 - (T0 + 70)) < 1.5, 'Evento ▶ salta al ciclo de presión (t = 70 s)');
    const winSel = d.getElementById('ecg-win');
    winSel.value = '30'; winSel.dispatchEvent(new w.Event('change'));
    check(R().ecgView.win === 30 && d.getElementById('ecg-wrap').style.height === '202px', 'ventana de 30 s: zoom en una sola fila');
    d.getElementById('ecg-fwd-big').click();
    check(Math.abs(R().ecgView.t - (R().data.ecgEnd - 30)) < 0.01 && R().ecgView.follow, '+1 min se detiene en lo último copiado y vuelve a seguirlo');
    const ecgCv = d.getElementById('hist-ecg-canvas');
    const tBefore = R().ecgView.t;
    const pe = (type, x) => { const e = new w.Event(type); e.clientX = x; e.button = 0; e.pointerId = 1; ecgCv.dispatchEvent(e); };
    pe('pointerdown', 100); pe('pointermove', 105); pe('pointermove', 102); pe('pointerup', 102);
    check(R().ecgView.t < tBefore, 'arrastrar el trazo hacia la derecha retrocede en el tiempo');
    const nav = d.getElementById('reg-ecg-nav');
    const pn = (type, x) => { const e = new w.Event(type); e.clientX = x; e.button = 0; e.pointerId = 2; nav.dispatchEvent(e); };
    pn('pointerdown', 0); pn('pointerup', 0);
    check(Math.abs(R().ecgView.t - R().data.ecgStart) < 0.01, 'clic en el navegador lleva a ese momento');
    d.getElementById('ecg-goto').value = '21:01:00';
    d.getElementById('ecg-goto').dispatchEvent(new w.Event('change'));
    check(Math.abs(R().ecgView.t + 15 - (T0 + 60)) < 0.01, '"Ir a" 21:01:00 centra el ECG en esa hora');

    console.log('- señal del ECG: filtrada, sin notch o cruda');
    const modeSel = d.getElementById('ecg-mode');
    check(modeSel.value === 'filt' && R().ecgView.mode === 'filt', 'arranca en 0,5–40 Hz + notch');
    const covers = () => R().ecgBuf && R().ecgBuf.ta <= R().ecgView.t && R().ecgBuf.tb >= R().ecgView.t + R().ecgView.win;
    await until(() => covers() && R().ecgBuf.mode === 'filt');
    const beatsT = (b) => b.beats.map((k) => +(b.ta + k / b.fs).toFixed(3)).filter((t) => t >= R().ecgView.t && t < R().ecgView.t + R().ecgView.win);
    const bFilt = beatsT(R().ecgBuf);
    const setMode = async (v) => { modeSel.value = v; modeSel.dispatchEvent(new w.Event('change')); return until(() => covers() && R().ecgBuf.mode === v); };
    check(await setMode('raw'), 'modo crudo: se rearma el tramo');
    const rb = R().ecgBuf;
    const vals = Array.from(rb.y).filter(Number.isFinite);
    const med = vals.slice().sort((a, b) => a - b)[vals.length >> 1];
    check(Math.abs(med) < 3 && rb.amp > 300, `crudo sin el offset de media escala (mediana ${med.toFixed(1)}, QRS ~${rb.amp.toFixed(0)} cuentas)`);
    check(JSON.stringify(beatsT(rb)) === JSON.stringify(bFilt) && bFilt.length > 5, `los latidos ● no cambian (${bFilt.length} en la ventana)`);
    check(/cruda del ADC/.test(d.getElementById('ecg-hint').textContent) && /· cruda/.test(d.getElementById('hist-ecg-time').textContent),
          'el texto de ayuda y el rótulo dicen que es la señal cruda');
    check(await setMode('bp'), 'modo sin notch');
    check(JSON.stringify(beatsT(R().ecgBuf)) === JSON.stringify(bFilt) && /sin notch/.test(d.getElementById('ecg-hint').textContent), 'mismos latidos y ayuda "sin notch"');
    check(await setMode('filt'), 'vuelve a filtrado');

    console.log('- presión completa');
    d.getElementById('prs-fit').click();
    check(R().layout.segs.length === 1 && R().prsView.span >= R().layout.total, '"Todos" muestra el ciclo completo');
    const span0 = R().prsView.span;
    d.getElementById('prs-zoom-in').click();
    check(R().prsView.span < span0 && !R().prsView.follow, 'acercar');
    d.getElementById('prs-last').click();
    check(R().prsView.follow && R().prsView.sel === 0, '"Último" vuelve a seguir el último ciclo');
    d.getElementById('prs-to-ecg').click();
    await tick(100);
    check(R().ecgView.win === 30 && R().ecgView.t <= T0 + 80 && R().ecgView.t >= T0 + 60, '"Ver ECG de este ciclo" lleva al ECG durante el ciclo');
    await tick(200);
    check(drawn.some((s) => /^PAS 122$/.test(s)) && drawn.some((s) => /^PAM 93$/.test(s)), 'el gráfico rotula PAS/PAM del Holter sobre la curva');

    console.log('- dos ciclos: separador con el tiempo comprimido');
    // Segundo ciclo sintético: las tramas de presión del primero, 30 min después (frames nuevos al final del archivo).
    const prsFrames = prio.filter((n) => (frames[n][1] >> 4) === 3);
    const H = w.HolterDB;
    const extra = prsFrames.map((n) => {
        const f = new Uint8Array(frames[n]);
        const t = (f[2] | f[3] << 8 | f[4] << 16 | f[5] << 24) >>> 0, idx = (f[6] | f[7] << 8 | f[8] << 16 | f[9] << 24) >>> 0;
        w32(f, 2, t + 1800); w32(f, 6, idx + 1800 * 250);
        const c = H.crc16(f, 510); f[510] = c & 255; f[511] = c >> 8;
        return f;
    });
    extra.forEach((f, k) => frames.push(f));
    const prio2 = prio.concat(extra.map((_, k) => total + k));
    prio2.slice(prio.length).forEach((n, k) => ws.onmessage({ data: bin(n, prio.length + k) }));
    await tick(700);
    send({ sd_frames: frames.length, sd_prio: prio2.length, sync: { target: true, session: T0, file: 0, next: total, pnext: prio2.length, active: true, bps: 6000 } });
    await tick();
    w.holterRecord.render();
    check(await until(() => R().data && R().data.cycles.length === 2), 'aparece el segundo ciclo');
    const gap = R().layout.segs.find((s) => s.gap);
    check(gap && Math.round(gap.real / 60) === 29 || (gap && Math.round(gap.real / 60) === 28), `separador entre ciclos: ${gap && Math.round(gap.real / 60)} min reales`);
    check(R().layout.total < 400, `eje comprimido: ${Math.round(R().layout.total)} s virtuales en vez de ~1900 s reales`);
    check(R().prsView.sel === 1, 'siguiendo: queda elegido el ciclo nuevo');
    d.getElementById('prs-prev').click();
    check(R().prsView.sel === 0 && !R().prsView.follow, '◀ Ciclo vuelve al anterior');
    d.getElementById('prs-fit').click();
    await tick(200);
    check(drawn.some((s) => /^\+2[89] min$/.test(s)), 'con "Todos" se rotula el separador "+29 min"');
    check(d.querySelectorAll('#hist-nibp-table tbody tr').length === 2, 'la tabla lista los dos ciclos');

    console.log(fails ? `registro (UI): ${fails} FALLAS` : 'registro (UI): OK');
    process.exit(fails ? 1 : 0);
})().catch((e) => { console.error(e); process.exit(1); });
