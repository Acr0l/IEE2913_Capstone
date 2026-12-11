// Prueba del dashboard (index.html + app.js reales) en jsdom, con WebSocket y fetch simulados.
const { JSDOM } = require(require.resolve('jsdom', { paths: [__dirname, process.cwd()] }));
const fs = require('fs');
const path = require('path');
const DATA = path.resolve(__dirname, process.argv[2] || '../data');

let fails = 0;
const check = (c, m) => { if (!c) { console.log('  FALLA: ' + m); fails++; } else console.log('  ok: ' + m); };
const tick = (ms = 20) => new Promise((r) => setTimeout(r, ms));

async function boot({ pinForStop = false, stopStatus = 200, query = '' } = {}) {
    const html = fs.readFileSync(path.join(DATA, 'index.html'), 'utf8').replace(/<script src="\/app.js"><\/script>/, '');
    const dom = new JSDOM(html, { runScripts: 'outside-only', pretendToBeVisual: true, url: 'http://192.168.4.1/' + query });
    const w = dom.window;
    const posts = [];
    const sockets = [];
    w.WebSocket = class {
        constructor() {
            sockets.push(this);
            this.readyState = 1;
            this.sent = [];
            this.listeners = {};
            setTimeout(() => { this.onopen && this.onopen(); (this.listeners.open || []).forEach((f) => f()); }, 0);
        }
        addEventListener(type, fn) { (this.listeners[type] = this.listeners[type] || []).push(fn); }
        send(m) { this.sent.push(m); }
        close() {}
    };
    // runScripts 'outside-only' no ejecuta <script src>: app.js agrega test_mode.js con ?test=1 y aquí se evalúa a mano.
    const appendChild = w.document.head.appendChild.bind(w.document.head);
    w.document.head.appendChild = (el) => {
        const r = appendChild(el);
        if (el.tagName === 'SCRIPT' && /test_mode\.js$/.test(el.src)) {
            setTimeout(() => { w.eval(fs.readFileSync(path.join(DATA, 'test_mode.js'), 'utf8')); el.onload && el.onload(); }, 0);
        }
        return r;
    };
    w.Element.prototype.scrollIntoView = function () {};
    w.HTMLDialogElement.prototype.showModal = function () { this.setAttribute('open', ''); };
    w.HTMLDialogElement.prototype.close = function () { this.removeAttribute('open'); this.dispatchEvent(new w.Event('close')); };
    w.HTMLCanvasElement.prototype.getContext = () => new Proxy({}, { get: () => () => {} , set: () => true });
    const alarms = { alarms: [
        { code: 0x01, name: 'Taquicardia', editable: true, unit: 'lpm', min: 60, max: 250, def: 120, cur: 130, decimals: false },
        { code: 0x11, name: 'Batería baja', editable: true, unit: '%', min: 5, max: 50, def: 15, cur: 15, decimals: false },
        { code: 0x12, name: 'Mala calidad de señal', editable: false },
        { code: 0x10, name: 'Electrodo desconectado (lead-off)', editable: false },
        // Parámetros del Modo Técnico de la sección de presión (alarm_table.cpp): no son alarmas.
        { code: 0x40, name: 'Válvula: polaridad del pin', editable: true, unit: '', min: 0, max: 1, def: 1, cur: 1,
          decimals: false, param: true, help: '0 = normal (pin en alto sella), 1 = invertida (pin en bajo sella)' },
        { code: 0x41, name: 'Oscilométrico: umbral sistólico', editable: true, unit: '%', min: 30, max: 95, def: 70, cur: 70,
          decimals: false, param: true, help: '% de la amplitud máxima donde se lee la PAS' },
        { code: 0x44, name: 'Presión: mV del punto alto', editable: true, unit: 'mV', min: 20, max: 3300, def: 350, cur: 350,
          decimals: false, param: true, help: 'mV del sensor a la presión del punto alto' },
        { code: 0x46, name: 'Presión: intervalo de día', editable: true, unit: 'min', min: 5, max: 60, def: 15, cur: 15,
          decimals: false, param: true, help: 'Cada cuánto se mide de día', divides: 60 },
    ] };
    w.fetch = async (url, opt) => {
        const j = (o, st = 200) => ({ ok: st < 300, status: st, json: async () => o });
        if (url === '/api/alarms') return j(alarms);
        if (url === '/api/config') return j({ pin_for_stop: pinForStop });
        const body = opt && opt.body ? JSON.parse(opt.body) : null;
        posts.push({ url, body });
        if (url === '/api/pin') return j({ status: 'ok' });
        if (url === '/api/session' && body.action === 'stop' && stopStatus !== 200) return j({ error: 'PIN incorrecto' }, stopStatus);
        return j({ status: 'ok' });
    };
    w.eval(fs.readFileSync(path.join(DATA, 'app.js'), 'utf8'));
    await tick();
    const send = async (o) => { sockets[sockets.length - 1].onmessage({ data: JSON.stringify(Object.assign({
        connected: true, valid: true, session: true, time_prog: true, sd: true, sd_err: false, settling: false,
        interrupted: false, nibp_measuring: false, nibp_last_valid: false,
        battery: 80, hr: 72, electrode: 0, pump: 0, valve: 0, fault: 0, sbp: null, dbp: null, map: null,
        ecg: [], ecg_gap: false, cmd_seq: 0, cmds: [], alarms: [] }, o)) }); await tick(5); };
    return { w, d: w.document, posts, send, sockets };
}
const vis = (el) => !el.classList.contains('hidden');

(async () => {
    console.log('- socket abierto pero sin telemetría (Nodo trabado): se reconecta y no muestra datos viejos');
    {
        const { d, send, sockets } = await boot();
        await send({ session: true });
        check(/Monitoreo en curso/.test(d.getElementById('hdr-session').textContent), 'con telemetría: monitoreo en curso');
        await tick(6200);
        check(sockets.length === 2, 'tras 4 s sin JSON abre otro socket');
        check(!/Monitoreo en curso/.test(d.getElementById('hdr-session').textContent), 'no sigue mostrando el último estado como actual');
        await send({ session: false });
        check(/Sin monitoreo/.test(d.getElementById('hdr-session').textContent), 'con el socket nuevo vuelve a mostrar el estado real');
    }
    console.log('- presión: midiendo / última válida / última fallida');
    {
        const { d, send } = await boot();
        await send({ nibp_measuring: true });
        check(vis(d.getElementById('nibp-note')) && /Midiendo/.test(d.getElementById('nibp-note').textContent), 'muestra "Midiendo presión…"');
        check(d.getElementById('v-sbp').textContent === '--', 'PAS en "--" mientras mide');
        await send({ nibp_measuring: false, nibp_last_valid: true, sbp: 118, dbp: 76, map: 90 });
        check(/Última lectura válida: \d\d:\d\d/.test(d.getElementById('nibp-note').textContent), 'tras terminar válido: "Última lectura válida: hh:mm"');
        check(d.getElementById('v-sbp').textContent === '118', 'PAS visible con la lectura');
        await send({ nibp_measuring: true, sbp: 118, dbp: 76, map: 90 });
        await send({ nibp_measuring: false, nibp_last_valid: false, sbp: 118, dbp: 76, map: 90 });
        check(/fallida/.test(d.getElementById('nibp-note').textContent) && d.getElementById('nibp-note').classList.contains('warn'), 'ciclo fallido: aviso "Última medición fallida" en tono de advertencia');
        await send({ session: false, nibp_measuring: false });
        check(!vis(d.getElementById('nibp-note')), 'sin monitoreo no queda ninguna nota');
        await send({ session: null, valid: false, connected: false, nibp_measuring: null, nibp_last_valid: null });
        check(!vis(d.getElementById('nibp-note')), 'sin datos (null) tampoco');
    }

    console.log('- primer mensaje con nibp_last_valid=true sin flanco no inventa hora');
    {
        const { d, send } = await boot();
        await send({ nibp_measuring: false, nibp_last_valid: true });
        check(!vis(d.getElementById('nibp-note')), 'sin flanco de bajada no hay nota');
    }

    console.log('- alarmas confirmadas que siguen activas');
    {
        const { d, send } = await boot();
        await send({ fault: 0x04, alarms: [] });
        check(vis(d.getElementById('alarm-confirmed')) && /Batería baja/.test(d.getElementById('alarm-confirmed').textContent), 'fault=batería baja sin banner: "Confirmada, sigue activa: Batería baja"');
        await send({ fault: 0x04, alarms: [0x11] });
        check(!vis(d.getElementById('alarm-confirmed')), 'si está en el banner no se duplica');
        check(vis(d.getElementById('alarm-banner')), 'el banner sigue mostrando la no confirmada');
        await send({ fault: 0x08, electrode: 1, alarms: [] });
        const t = d.getElementById('alarm-confirmed').textContent;
        check(/Mala calidad/.test(t) && /Electrodo/.test(t), 'mala calidad y lead-off activos se listan');
        await send({ fault: 0, electrode: 0, alarms: [] });
        check(!vis(d.getElementById('alarm-confirmed')), 'al limpiarse la condición desaparece');
        await send({ fault: 0x10, alarms: [] });
        check(!vis(d.getElementById('alarm-confirmed')), 'el bit de comunicación (0x15, local) no se lista');
    }

    console.log('- Detener durante la estabilización');
    {
        const { d, send } = await boot();
        await send({ settling: true });
        check(d.getElementById('session-start-btn').disabled === true, 'Iniciar sigue bloqueado');
        check(d.getElementById('session-stop-btn').disabled === false, 'Detener disponible');
    }

    console.log('- PIN para detener (REQUIRE_PIN_FOR_STOP=1)');
    {
        const { d, posts, send } = await boot({ pinForStop: true, stopStatus: 403 });
        await send({});
        d.getElementById('session-stop-btn').click();
        check(d.getElementById('stop-dialog').hasAttribute('open') && vis(d.getElementById('stop-pin-row')), 'el diálogo pide el PIN');
        d.getElementById('stop-confirm-btn').click();
        await tick();
        check(posts.filter((p) => p.url === '/api/session').length === 0 && vis(d.getElementById('stop-error')), 'sin PIN no se envía nada');
        d.getElementById('stop-pin').value = '9999';
        d.getElementById('stop-confirm-btn').click();
        await tick(30);
        const p = posts.find((x) => x.url === '/api/session');
        check(p && p.body.action === 'stop' && p.body.pin === '9999', 'se envía action=stop con el PIN');
        check(d.getElementById('stop-dialog').hasAttribute('open') && /PIN incorrecto/.test(d.getElementById('stop-error').textContent), '403: el diálogo se reabre con "PIN incorrecto"');
    }

    console.log('- sin REQUIRE_PIN_FOR_STOP el flujo es el de siempre');
    {
        const { d, posts, send } = await boot({ pinForStop: false });
        await send({});
        d.getElementById('session-stop-btn').click();
        check(!vis(d.getElementById('stop-pin-row')), 'no se pide PIN');
        d.getElementById('stop-confirm-btn').click();
        await tick(30);
        const p = posts.find((x) => x.url === '/api/session');
        check(p && p.body.action === 'stop' && !('pin' in p.body), 'stop sin campo pin');
    }

    console.log('- Modo Técnico: umbral "último enviado"');
    {
        const { d, w, send } = await boot();
        await send({});
        d.getElementById('tech-open-btn').click();
        d.getElementById('tech-pin').value = '1234';
        d.getElementById('tech-pin-form').dispatchEvent(new w.Event('submit', { cancelable: true }));
        await tick(40);
        d.getElementById('alarm-btn').click();
        d.getElementById('alarm-opt-1').click();
        check(/último enviado: 130/.test(d.getElementById('thr-hint').textContent), 'el hint muestra 130 (cur), no el default 120');
        check(d.getElementById('thr-value').placeholder === '130', 'el placeholder es el último enviado');
    }

    console.log('- Modo Técnico: parámetros de la sección de presión');
    {
        const { d, w, posts, send } = await boot();
        await send({});
        d.getElementById('tech-open-btn').click();
        d.getElementById('tech-pin').value = '1234';
        d.getElementById('tech-pin-form').dispatchEvent(new w.Event('submit', { cancelable: true }));
        await tick(40);
        const val = d.getElementById('thr-value'), hint = d.getElementById('thr-hint'), err = d.getElementById('thr-error');
        const btn = d.getElementById('thr-submit-btn');
        const type = (t) => { val.value = t; val.dispatchEvent(new w.Event('input')); };
        for (const c of [0x40, 0x41, 0x44, 0x46]) check(!!d.getElementById('alarm-opt-' + c), `0x${c.toString(16)} aparece en la lista`);

        d.getElementById('alarm-btn').click();
        d.getElementById('alarm-opt-' + 0x46).click();
        check(/último enviado: 15/.test(hint.textContent) && /Cada cuánto se mide de día/.test(hint.textContent), `intervalo: "${hint.textContent}"`);
        type('7');
        check(btn.disabled && vis(err) && /Debe dividir a 60/.test(err.textContent), '7 min no divide a una hora: no se puede enviar');
        type('4');
        check(btn.disabled && /Fuera de rango/.test(err.textContent), '4 min: fuera de rango');
        type('10');
        check(!btn.disabled && !vis(err), '10 min: válido');
        btn.click();
        await tick(30);
        const p = posts.find((x) => x.url === '/api/threshold');
        check(p && p.body.alarm_code === 0x46 && p.body.value === 10 && p.body.pin === '1234', `POST /api/threshold ${JSON.stringify(p && p.body)}`);

        d.getElementById('alarm-btn').click();
        d.getElementById('alarm-opt-' + 0x40).click();
        check(/0 = normal/.test(hint.textContent) && /Rango: 0–1 ·/.test(hint.textContent), `polaridad: "${hint.textContent}"`);
        type('2');
        check(btn.disabled, 'polaridad 2: no se puede enviar');
        type('0');
        check(!btn.disabled, 'polaridad 0: válida');

        d.getElementById('alarm-btn').click();
        d.getElementById('alarm-opt-' + 0x41).click();
        type('70,5');
        check(btn.disabled && /No acepta decimales/.test(err.textContent), 'umbral sistólico con decimales: no se puede enviar');
        // Un parámetro no es una alarma: no cambia los límites que muestra el dashboard ni aparece como alarma.
        await send({ alarms: [0x14] });
        check(vis(d.getElementById('alarm-banner')), 'la alarma 0x14 del Holter se sigue mostrando');
    }

    console.log('- Modo Técnico: borrar la microSD del Holter');
    {
        const { d, w, posts, send } = await boot();
        await send({ session: true });
        d.getElementById('tech-open-btn').click();
        d.getElementById('tech-pin').value = '1234';
        d.getElementById('tech-pin-form').dispatchEvent(new w.Event('submit', { cancelable: true }));
        await tick(40);
        const btn = d.getElementById('sd-erase-btn'), st = d.getElementById('sd-erase-status');
        check(btn.disabled === true, 'con monitoreo en curso el botón está deshabilitado');
        await send({ session: false, sd_erase: { state: 'ok', files: 9 } });   // resultado viejo, de otro borrado
        check(btn.disabled === false, 'en Reposo se habilita');
        btn.click();
        check(posts.filter((p) => p.url === '/api/sd_erase').length === 0 && /Clic de nuevo/.test(btn.textContent), 'el primer clic solo arma el botón');
        btn.click();
        await tick(20);
        const p = posts.find((x) => x.url === '/api/sd_erase');
        check(p && p.body.pin === '1234', 'el segundo clic pide el borrado con el PIN');
        check(btn.disabled === true, 'mientras se borra el botón queda deshabilitado');
        await send({ session: false, cmd_seq: 1, cmds: [{ seq: 1, type: 3, ok: true, reason: 0 }], sd_erase: { state: 'ok', files: 9 } });
        check(!/libre/.test(st.textContent), 'no confunde el resultado del borrado anterior con el nuevo');
        await send({ session: false, cmd_seq: 1, sd_erase: { state: 'running', files: 0 } });
        check(/Borrando/.test(st.textContent), `avance: "${st.textContent}"`);
        await send({ session: false, cmd_seq: 1, sd_erase: { state: 'ok', files: 3 } });
        check(/Tarjeta libre: 3 registros borrados/.test(st.textContent) && st.classList.contains('status-ok'), `resultado: "${st.textContent}"`);
        check(btn.disabled === false, 'al terminar se vuelve a habilitar');
    }

    console.log('- enlace BLE (RSSI) y causa del reinicio del Holter');
    {
        const { w, d, send } = await boot();
        w.eval(fs.readFileSync(path.join(DATA, 'holter_db.js'), 'utf8'));
        const badge = d.getElementById('conn-badge');
        await send({ rssi: -62, link_drops: 0 });
        check(/Conectado · señal buena/.test(badge.textContent) && badge.classList.contains('badge-on'), `señal buena: "${badge.textContent}"`);
        check(/RSSI -62 dBm/.test(badge.title), `detalle en el título: "${badge.title}"`);
        await send({ rssi: -91, link_drops: 4 });
        check(/señal débil/.test(badge.textContent) && badge.classList.contains('badge-warn') && /4 corte/.test(badge.title),
              `señal débil en ámbar con los cortes: "${badge.textContent}" / "${badge.title}"`);
        await send({ connected: false, valid: false, rssi: null, link_drops: 5 });
        check(badge.textContent === 'Sin conexión' && badge.classList.contains('badge-off'), 'sin conexión');
        await send({ session: false, interrupted: true, rssi: -70, reset: { kind: 1, detail: 0 } });
        const note = d.getElementById('interrupted-notice');
        check(vis(note) && /corte de alimentación/.test(note.textContent), `sesión cortada por alimentación: "${note.textContent.trim().replace(/\s+/g, ' ')}"`);
        await send({ session: false, interrupted: true, reset: { kind: 3, detail: 4 } });
        check(/watchdog: SD sin actividad/.test(note.textContent), `watchdog con el hilo: "${d.getElementById('interrupted-cause').textContent}"`);
        await send({ session: false, interrupted: true, reset: { kind: 4, detail: (2 << 3) | 4 } });
        check(/desborde de pila en envío BLE/.test(note.textContent), `error fatal: "${d.getElementById('interrupted-cause').textContent}"`);
        await send({ session: false, interrupted: true, reset: null });
        check(d.getElementById('interrupted-cause').textContent === '', 'Holter con firmware anterior: sin causa');
    }

    console.log('- presión: próxima medición y medición no realizada');
    {
        const { w, d, send } = await boot();
        w.eval(fs.readFileSync(path.join(DATA, 'holter_db.js'), 'utf8'));
        const note = d.getElementById('nibp-note');
        await send({ nibp_last: { result: 0, reason: 0, seq: 0 }, nibp_next_s: 58 });
        check(vis(note) && /Primera medición de presión en 58 s/.test(note.textContent), `al iniciar: "${note.textContent}"`);
        await send({ nibp_last: { result: 4, reason: 4, seq: 1 }, nibp_next_s: 1790 });
        check(note.classList.contains('warn') && /no realizada \(batería baja\)/.test(note.textContent) && /próxima en ~30 min/.test(note.textContent),
              `omitida: "${note.textContent}"`);
        await send({ nibp_last: { result: 3, reason: 4, seq: 2 }, nibp_next_s: 1700 });
        check(/abortada \(bomba\)/.test(note.textContent), `abortada: "${note.textContent}"`);
        await send({ nibp_last: { result: 3, reason: 1, seq: 3 }, nibp_next_s: 900 });
        check(/abortada \(presión máxima \(software\)\)/.test(note.textContent), `presión máxima: "${note.textContent}"`);
        await send({ nibp_last: { result: 5, reason: 1, seq: 4 }, nibp_next_s: 880 });
        check(note.classList.contains('warn') && /falla del sistema de actuación: la presión de la manga no subió/.test(note.textContent),
              `falla de actuación: "${note.textContent}"`);
        await send({ nibp_measuring: true, nibp_last: { result: 3, reason: 4, seq: 2 } });
        check(/Midiendo/.test(note.textContent), 'midiendo');
        await send({ nibp_measuring: false, nibp_last_valid: true, sbp: 120, dbp: 80, map: 93, nibp_last: { result: 1, reason: 0, seq: 3 }, nibp_next_s: 1600 });
        check(/Última lectura válida: .+ · próxima en ~27 min/.test(note.textContent) && !note.classList.contains('warn'),
              `válida: "${note.textContent}"`);
    }

    console.log('- qué electrodo se soltó (solo con el dato vigente de la telemetría)');
    {
        const { d, send } = await boot();
        const ic = d.getElementById('ic-electrode');
        await send({ electrode: 0 });
        check(ic.textContent === 'Electrodos' && ic.classList.contains('ok'), 'electrode=0: "Electrodos" en OK');
        await send({ electrode: 1, alarms: [0x10] });
        check(ic.textContent === 'Electrodo + suelto' && ic.classList.contains('fail'), `electrode=1: "${ic.textContent}"`);
        check(/Electrodo desconectado \(lead-off\) \(\+\)/.test(d.getElementById('alarm-text').textContent),
              `banner con cuál: "${d.getElementById('alarm-text').textContent}"`);
        await send({ electrode: 2, alarms: [0x10] });
        check(ic.textContent === 'Electrodo − suelto', `electrode=2: "${ic.textContent}"`);
        await send({ electrode: 3, alarms: [] });
        check(ic.textContent === 'Electrodos + y − sueltos', `electrode=3: "${ic.textContent}"`);
        check(/\(\+ y −\)/.test(d.getElementById('alarm-confirmed').textContent), 'confirmada que sigue activa: dice cuáles');
        await send({ electrode: null, alarms: [0x10], valid: false });
        check(ic.textContent === 'Electrodos' && ic.classList.contains('na'), 'sin dato vigente (null): "Electrodos" como siempre');
        check(d.getElementById('alarm-text').textContent === 'Electrodo desconectado (lead-off)',
              `sin dato vigente el banner no nombra electrodo: "${d.getElementById('alarm-text').textContent}"`);
    }

    console.log('- sin ?test=1 no hay modo prueba');
    {
        const { d, send, sockets } = await boot();
        await tick(30);
        await send({ ecg_seqs: [1, 2] });
        check(!d.getElementById('test-panel'), 'sin panel de prueba');
        check(sockets[0].sent.length === 0, 'no se manda ningún ping');
    }

    console.log('- modo prueba con ?test=1: pings, pongs, ecg_seqs y CSV');
    {
        const { w, d, send, sockets } = await boot({ query: '?test=1' });
        await tick(40);
        const ws = sockets[sockets.length - 1];
        check(!!d.getElementById('test-panel'), 'panel MODO PRUEBA visible');
        check(ws && ws.sent[0] === 'p,1', `primer ping al abrir: ${ws && ws.sent[0]}`);
        ws.onmessage({ data: 'P,1,123456789' });
        await send({ hr: 75, ecg_seqs: [40, 41] });
        check(d.getElementById('v-hr').textContent === '75', 'el dashboard sigue funcionando igual');
        await send({ ecg_seqs: [43] });
        ws.onmessage({ data: 'P,999,1' });   // pong de un ping que no existe: se ignora
        const csv = w.__holterTest._csv().split('\n');
        check(csv.includes('kind,id,t_send_ms,t_recv_ms,t_nodo_us,seq'), 'CSV con encabezado de columnas');
        const pings = csv.filter((l) => l.startsWith('ping,'));
        check(pings.length === 1 && /^ping,1,[\d.]+,[\d.]+,123456789,$/.test(pings[0]), `fila de ping: ${pings[0]}`);
        const rx = csv.filter((l) => l.startsWith('rx,')).map((l) => Number(l.split(',')[5]));
        check(JSON.stringify(rx) === '[40,41,43]', `filas rx con cada seq: ${JSON.stringify(rx)}`);
        check(csv.some((l) => l.startsWith('ws,1,')), 'registra la apertura del WebSocket');
        await tick(1100);   // el panel se refresca con cada ping (1 s)
        check(/paquetes 3 · pings 1\/2/.test(d.getElementById('test-stats').textContent),
              `contador en el panel: "${d.getElementById('test-stats').textContent}"`);
    }

    console.log(fails ? `dashboard: ${fails} FALLAS` : 'dashboard: OK');
    process.exit(fails ? 1 : 0);
})();
