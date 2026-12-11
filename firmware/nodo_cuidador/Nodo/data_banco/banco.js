'use strict';
// ============================================================
//  banco.js — Dashboard del banco de pruebas (servido por el Nodo de banco, env "banco").
//
//  Habla con el Holter a través del Nodo, que es un puente transparente (src/banco/banco_nodo.h):
//    - binario Nodo -> navegador: [canal][payload] (respuestas, estado, log; banco_proto.js decodifica);
//    - binario navegador -> Nodo: una orden [seq][op][args];
//    - texto "k" cada 1 s: keepalive (si deja de llegar, el Holter aplica la política «Al perder el enlace»);
//    - texto JSON del Nodo: enlace BLE, RSSI, MTU.
//  Al enlazarse con el Holter lee su firmware y la tabla de parámetros completa (nombre, unidad, rango, valor por
//  defecto y opciones): este archivo no duplica la tabla, arma los controles con lo que el Holter informa.
//
//  ?sim=1 carga banco_sim.js: un Holter simulado en el navegador, para probar el dashboard sin hardware.
// ============================================================
(function () {
    const P = window.BancoProto;
    const $ = (id) => document.getElementById(id);
    const SIM = new URLSearchParams(location.search).get('sim') === '1';

    const RESP_TIMEOUT_MS = 4000;
    const RESP_TIMEOUT_MS_REF = { v: RESP_TIMEOUT_MS };   // las órdenes de la SD usan un plazo mayor
    const STALE_MS = 3000;
    const KA_MS = 1000;
    const LOG_MAX = 3000;

    let ws = null;
    let wsOpen = false;
    let nodo = null;            // último JSON del Nodo
    let holterUp = false;       // enlace BLE con el Holter, según el Nodo
    let lastStatus = null;
    let lastStatusAt = 0;
    let sysInfo = null;
    const params = new Map();   // id -> definición + valor vigente
    let syncing = false;

    // ============================================================ Consola
    const logLines = [];
    const logEl = $('log');
    const two = (n) => String(n).padStart(2, '0');
    const clock = () => {
        const d = new Date();
        return `${two(d.getHours())}:${two(d.getMinutes())}:${two(d.getSeconds())}.${String(d.getMilliseconds()).padStart(3, '0')}`;
    };
    const fmtUp = (ms) => {
        const s = Math.floor(ms / 1000);
        return `+${two(Math.floor(s / 3600))}:${two(Math.floor(s / 60) % 60)}:${two(s % 60)}.${String(ms % 1000).padStart(3, '0')}`;
    };
    const SRC_TXT = { holter: 'Holter', nodo: 'Nodo', dash: 'Dashboard' };

    function lineEl(l) {
        const div = document.createElement('div');
        div.className = 'l' + l.nivel + (l.cls ? ' ' + l.cls : '');
        const src = document.createElement('span');
        src.className = 'src';
        src.textContent = `[${l.t} ${SRC_TXT[l.src]}${l.up ? ' ' + l.up : ''}] `;
        div.appendChild(src);
        div.appendChild(document.createTextNode(l.txt));
        return div;
    }

    function addLog(src, nivel, txt, cls, upMs) {
        const l = { t: clock(), src, nivel, txt, cls, up: upMs !== undefined ? fmtUp(upMs) : '' };
        logLines.push(l);
        if (logLines.length > LOG_MAX) {
            logLines.splice(0, logLines.length - LOG_MAX);
            if (logEl.firstChild) logEl.removeChild(logEl.firstChild);
        }
        if (nivel <= Number($('log-level').value)) {
            logEl.appendChild(lineEl(l));
            if ($('log-follow').checked) logEl.scrollTop = logEl.scrollHeight;
        }
    }

    function renderLog() {
        const max = Number($('log-level').value);
        logEl.textContent = '';
        for (const l of logLines) if (l.nivel <= max) logEl.appendChild(lineEl(l));
        logEl.scrollTop = logEl.scrollHeight;
    }
    $('log-level').addEventListener('change', renderLog);
    $('log-clear').addEventListener('click', () => { logLines.length = 0; renderLog(); });
    $('log-save').addEventListener('click', () => {
        const txt = logLines.map((l) => `[${l.t} ${SRC_TXT[l.src]}${l.up ? ' ' + l.up : ''}] ${P.LOG_TXT[l.nivel] || ''} ${l.txt}`).join('\n');
        download(`banco_log_${stamp()}.txt`, 'text/plain', txt + '\n');
    });

    function stamp() {
        const d = new Date();
        return `${d.getFullYear()}${two(d.getMonth() + 1)}${two(d.getDate())}_${two(d.getHours())}${two(d.getMinutes())}${two(d.getSeconds())}`;
    }

    function download(name, type, content) {
        const a = document.createElement('a');
        a.href = URL.createObjectURL(new Blob([content], { type }));
        a.download = name;
        document.body.appendChild(a);
        a.click();
        setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
    }

    // ============================================================ Órdenes
    let seqNext = 1;
    const pending = new Map();   // seq -> { label, quiet, resolve, timer }

    function fakeResp(op, rc) { return { seq: 0, op, rc, errno: 0, data: new Uint8Array(0) }; }

    // Envía una orden y resuelve con la respuesta del Holter (o una falla local: sin Nodo, sin respuesta).
    function send(op, fill, label, opts) {
        const quiet = !!(opts && opts.quiet);
        if (!wsOpen) {
            addLog('dash', 2, `✗ ${label}: sin conexión con el Nodo`);
            return Promise.resolve(fakeResp(op, P.RC.NODO));
        }
        const seq = seqNext;
        seqNext = seqNext >= 255 ? 1 : seqNext + 1;
        const bytes = P.cmd(seq, op, fill);
        if (!quiet) addLog('dash', 3, '→ ' + label, 'cmd');
        return new Promise((resolve) => {
            const old = pending.get(seq);
            if (old) { clearTimeout(old.timer); old.resolve(fakeResp(op, P.RC.TIMEOUT)); }
            const tmo = RESP_TIMEOUT_MS_REF.v;
            const timer = setTimeout(() => {
                pending.delete(seq);
                addLog('dash', 2, `✗ ${label}: el Holter no respondió en ${tmo / 1000} s`);
                resolve(fakeResp(op, P.RC.TIMEOUT));
            }, tmo);
            pending.set(seq, { label, quiet, resolve, timer });
            ws.send(bytes);
        });
    }

    function onResp(r) {
        const p = pending.get(r.seq);
        if (!p) return;
        pending.delete(r.seq);
        clearTimeout(p.timer);
        if (r.rc === P.RC.OK) {
            if (!p.quiet) addLog('dash', 3, `← ${p.label}: OK`, 'cmd');
        } else {
            addLog('dash', 2, `✗ ${p.label}: ${P.RC_TXT[r.rc] || 'rc ' + r.rc}${r.errno ? ` (errno ${r.errno})` : ''}`);
        }
        p.resolve(r);
    }

    function failAllPending() {
        for (const [, p] of pending) { clearTimeout(p.timer); p.resolve(fakeResp(0, P.RC.NODO)); }
        pending.clear();
    }

    // ============================================================ WebSocket
    function connect() {
        ws = SIM ? new window.BancoSim.FakeSocket() : new WebSocket(`ws://${location.host}/ws`);
        ws.binaryType = 'arraybuffer';
        ws.onopen = () => {
            wsOpen = true;
            addLog('dash', 3, SIM ? 'Conectado al Holter SIMULADO (?sim=1)' : 'Conectado al Nodo de banco');
            refresh();
        };
        ws.onclose = () => {
            if (wsOpen) addLog('dash', 2, 'Se cerró la conexión con el Nodo; reintentando');
            wsOpen = false;
            holterUp = false;
            nodo = null;
            failAllPending();
            refresh();
            setTimeout(connect, 1500);
        };
        ws.onerror = () => {};
        ws.onmessage = (ev) => {
            if (typeof ev.data === 'string') onNodoJson(ev.data);
            else onBinary(new Uint8Array(ev.data));
        };
    }

    function onBinary(u8) {
        if (u8.length < 1) return;
        const body = u8.subarray(1);
        try {
            switch (u8[0]) {
                case P.CH.RESP: onResp(P.decodeResp(body)); break;
                case P.CH.STATUS: onStatus(P.decodeStatus(body)); break;
                case P.CH.LOG: { const l = P.decodeLog(body); addLog('holter', l.nivel, l.texto, null, l.t_ms); break; }
                case P.CH.STREAM: onStream(P.decodeStream(body)); break;
                default: break;
            }
        } catch (e) {
            addLog('dash', 1, 'Mensaje del Holter ilegible: ' + e.message);
        }
    }

    function onNodoJson(s) {
        let j;
        try { j = JSON.parse(s); } catch (e) { return; }
        if (j.t !== 'nodo') return;
        const was = holterUp;
        nodo = j;
        holterUp = !!j.enlace;
        if (holterUp && !was) {
            addLog('nodo', 3, `Holter de banco enlazado (${j.holter}, MTU ${j.mtu})`);
            syncFromHolter();
        } else if (!holterUp && was) {
            addLog('nodo', 2, 'Se perdió el enlace BLE con el Holter; el Nodo lo sigue buscando');
            lastStatus = null;
        }
        refresh();
    }

    setInterval(() => { if (wsOpen) ws.send('k'); }, KA_MS);

    // ============================================================ Lectura inicial del Holter
    async function syncFromHolter() {
        if (syncing) return;
        syncing = true;
        try {
            const r = await send(P.OP.SYS_INFO, null, 'datos del Holter', { quiet: true });
            if (r.rc !== P.RC.OK) return;
            sysInfo = P.decodeSysInfo(r.data);
            if (sysInfo.proto !== P.VERSION) {
                addLog('dash', 1, `El Holter usa el protocolo ${sysInfo.proto} y este dashboard el ${P.VERSION}: actualizar uno de los dos`);
            }
            params.clear();
            for (let i = 0; i < sysInfo.n_params; i++) {
                const ri = await send(P.OP.PARAM_INFO, P.args.paramIdx(i), 'parámetro ' + i, { quiet: true });
                if (ri.rc !== P.RC.OK) continue;
                const d = P.decodeParamInfo(ri.data);
                const rv = await send(P.OP.PARAM_GET, P.args.paramId(d.id), d.nombre, { quiet: true });
                d.valor = rv.rc === P.RC.OK ? P.decodeParamValue(rv.data).valor : d.def;
                params.set(d.id, d);
            }
            addLog('dash', 3, `Holter ${sysInfo.fw} (${sysInfo.build}): ${params.size} parámetros leídos`);
            renderParams();
            renderCfg();
            refresh();
        } finally {
            syncing = false;
        }
    }

    // ============================================================ Parámetros
    const rows = new Map();   // id -> { row, ctrl }

    function fmtVal(d, v) {
        if (d.tipo === P.PTYPE.ENUM) {
            const t = d.opciones[Math.round(v) - d.min];
            return t !== undefined ? t : String(v);
        }
        if (d.tipo === P.PTYPE.INT) return String(Math.round(v));
        return String(Number(v.toPrecision(7)));
    }

    function renderParams() {
        rows.clear();
        for (const box of document.querySelectorAll('.params[data-grupo]')) box.textContent = '';
        for (const d of params.values()) {
            const box = document.querySelector(`.params[data-grupo="${d.grupo}"]`);
            if (!box) continue;
            const name = document.createElement('div');
            name.className = 'pn';
            name.textContent = d.nombre;
            const pc = document.createElement('div');
            pc.className = 'pc';
            let ctrl;
            if (d.tipo === P.PTYPE.ENUM) {
                ctrl = document.createElement('select');
                d.opciones.forEach((t, i) => {
                    const o = document.createElement('option');
                    o.value = String(d.min + i);
                    o.textContent = t;
                    ctrl.appendChild(o);
                });
            } else {
                ctrl = document.createElement('input');
                ctrl.type = 'number';
                ctrl.min = String(d.min);
                ctrl.max = String(d.max);
                ctrl.step = d.tipo === P.PTYPE.INT ? '1' : 'any';
            }
            ctrl.setAttribute('aria-label', d.nombre);
            ctrl.addEventListener('change', () => {
                const v = Number(ctrl.value);
                if (!Number.isFinite(v)) { syncRow(d.id); return; }
                setParam(d.id, v);
            });
            pc.appendChild(ctrl);
            if (d.unidad) pc.appendChild(document.createTextNode(' ' + d.unidad));
            const def = document.createElement('div');
            def.className = 'pd';
            def.textContent = 'producción: ' + fmtVal(d, d.def) + (d.unidad && d.tipo !== P.PTYPE.ENUM ? ' ' + d.unidad : '');
            pc.appendChild(def);
            box.append(name, pc);
            rows.set(d.id, { pc, ctrl });
            syncRow(d.id);
        }
    }

    function syncRow(id) {
        const d = params.get(id);
        const r = rows.get(id);
        if (!d || !r) return;
        r.ctrl.value = d.tipo === P.PTYPE.FLOAT ? String(Number(d.valor.toPrecision(7))) : String(Math.round(d.valor));
        r.pc.classList.toggle('changed', d.valor !== d.def);
    }

    async function setParam(id, v) {
        const d = params.get(id);
        if (!d) return;
        const r = await send(P.OP.PARAM_SET, P.args.paramSet(id, v),
            `${d.nombre} = ${fmtVal(d, v)}${d.unidad && d.tipo !== P.PTYPE.ENUM ? ' ' + d.unidad : ''}`);
        if (r.rc === P.RC.OK) d.valor = P.decodeParamValue(r.data).valor;
        syncRow(id);
        renderCfg();
    }

    async function rereadValues() {
        for (const d of params.values()) {
            const rv = await send(P.OP.PARAM_GET, P.args.paramId(d.id), d.nombre, { quiet: true });
            if (rv.rc === P.RC.OK) d.valor = P.decodeParamValue(rv.data).valor;
            syncRow(d.id);
        }
        renderCfg();
    }

    $('p-defaults').addEventListener('click', async () => {
        const r = await send(P.OP.PARAM_DEFAULTS, null, 'parámetros a los valores de producción');
        if (r.rc === P.RC.OK) await rereadValues();
    });
    $('p-reload').addEventListener('click', () => { if (holterUp) syncFromHolter(); });
    $('p-save').addEventListener('click', () => {
        const preset = {
            tipo: 'holter_banco_preset', proto: P.VERSION, fw: sysInfo ? sysInfo.fw : null, fecha: new Date().toISOString(),
            params: [...params.values()].map((d) => ({ id: d.id, nombre: d.nombre, valor: d.valor })),
        };
        download(`banco_preset_${stamp()}.json`, 'application/json', JSON.stringify(preset, null, 2) + '\n');
    });
    $('p-load-btn').addEventListener('click', () => $('p-load').click());
    $('p-load').addEventListener('change', async () => {
        const f = $('p-load').files[0];
        $('p-load').value = '';
        if (!f) return;
        let preset;
        try { preset = JSON.parse(await f.text()); } catch (e) { addLog('dash', 1, 'El preset no es un JSON válido'); return; }
        if (!preset || preset.tipo !== 'holter_banco_preset' || !Array.isArray(preset.params)) {
            addLog('dash', 1, 'El archivo no es un preset del banco');
            return;
        }
        addLog('dash', 3, `Cargando preset (${preset.params.length} parámetros, ${preset.fecha || 'sin fecha'})`);
        for (const p of preset.params) {
            if (!params.has(p.id)) { addLog('dash', 2, `Preset: el Holter no tiene el parámetro ${p.id} (${p.nombre})`); continue; }
            if (params.get(p.id).valor !== p.valor) await setParam(p.id, p.valor);
        }
    });

    // Lo que se sintonizó en el banco, escrito como lo usa producción (app_config.h y nibp_hw.c).
    const PROD = {
        20: (v) => `#define NIBP_PUMP_PWM_HZ              ${Math.round(v)}`,
        22: (v) => `#define NIBP_VALVE_PWM_HZ             ${Math.round(v)}`,
        24: (v) => (v === 0 ? '#define NIBP_VALVE_ENERGIZED_SEALS    1   /* NA: energizada = sellada */'
            : '#define NIBP_VALVE_ENERGIZED_SEALS    0   /* NC: OJO, nibp_hw.c exige 1 (BUILD_ASSERT): hay que cambiar el código */'),
        21: (v) => (v === 0 ? '/* bomba: polaridad PWM normal (como nibp_hw.c) */'
            : '/* bomba: polaridad INVERTIDA: en producción cambiar pwm_apply() de nibp_hw.c (usa polaridad normal) */'),
        23: (v) => `#define NIBP_VALVE_PWM_INVERTED       ${v === 0 ? 0 : 1}   /* válvula: polaridad ${v === 0 ? 'normal' : 'invertida'} (también ajustable en el Modo Técnico, 0x40) */`,
        // La recta de producción son dos puntos enteros: NIBP_CAL_ZERO_MV (0 mmHg) y NIBP_CAL_SPAN_MV a NIBP_CAL_SPAN_MMHG
        // (190). También se ajustan sin recompilar desde el Modo Técnico del Nodo (0x43, 0x44 y 0x45).
        40: (v) => `#define NIBP_CAL_ZERO_MV              ${Math.round(v)}`,
        41: (v) => `#define NIBP_CAL_SPAN_MV              (NIBP_CAL_ZERO_MV + ${Math.round(v * 190)})   /* ${Number(v.toFixed(4))} mV/mmHg con NIBP_CAL_SPAN_MMHG = 190 */`,
        42: (v) => `#define BATTERY_DIVIDER_RATIO         ${Number(v.toFixed(4))}f`,
    };

    function renderCfg() {
        const out = [];
        for (const id of Object.keys(PROD).map(Number).sort((a, b) => a - b)) {
            const d = params.get(id);
            if (!d) continue;
            const line = PROD[id](d.valor);
            out.push(line + (d.valor !== d.def ? '   // <- distinto de producción' : ''));
        }
        if (params.has(20) && !Number.isInteger(params.get(20).valor)) out.push('/* La frecuencia de producción es entera: se redondeó. */');
        $('p-cfg').value = out.length ? out.join('\n') : '(se completa al leer los parámetros del Holter)';
    }

    // ============================================================ Dominios y actuadores
    const SW = {
        'sw-vcc': { op: P.OP.VCC, name: 'VCC (P0.13)', key: 'vcc' },
        'sw-div': { op: P.OP.BATT_DIV, name: 'Divisor de batería (P1.00)', key: 'div' },
        'sw-rail': { op: P.OP.RAIL, name: 'Riel de actuadores (P0.09)', key: 'riel' },
    };
    for (const [id, s] of Object.entries(SW)) {
        $(id).addEventListener('click', async () => {
            const a = lastStatus && lastStatus.blocks.alim;
            const on = !(a && a[s.key]);
            $(id).disabled = true;
            await send(s.op, P.args.onoff(on), `${s.name}: ${on ? 'encender' : 'apagar'}`);
            $(id).disabled = false;
        });
    }

    $('paro').addEventListener('click', () => send(P.OP.PARO, null, 'PARO'));
    $('act-zero').addEventListener('click', () => send(P.OP.ACT_ZERO, null, 'bomba 0 y válvula abierta'));
    $('act-vent').addEventListener('click', () => send(P.OP.VENT, null, 'apagar y vaciar'));

    // Controles deslizantes: mientras se mueven, el estado que llega no los pisa.
    const editing = { pump: false, valve: false };

    function bindSlider(key, rangeId, numId, apply) {
        const range = $(rangeId);
        const num = $(numId);
        const clamp = (v) => Math.max(0, Math.min(100, Math.round(v * 10) / 10));
        const commit = (v) => {
            v = clamp(v);
            range.value = String(v);
            num.value = String(v);
            apply(v);
            setTimeout(() => { editing[key] = false; }, 600);
        };
        range.addEventListener('pointerdown', () => { editing[key] = true; });
        range.addEventListener('input', () => { editing[key] = true; num.value = range.value; });
        range.addEventListener('change', () => commit(Number(range.value)));
        num.addEventListener('focus', () => { editing[key] = true; });
        num.addEventListener('change', () => { if (Number.isFinite(Number(num.value))) commit(Number(num.value)); });
        num.addEventListener('blur', () => { setTimeout(() => { editing[key] = false; }, 600); });
        for (const b of document.querySelectorAll(`.quick[data-target="${key}"] button`)) {
            b.addEventListener('click', () => { editing[key] = true; commit(Number(b.dataset.v)); });
        }
    }

    bindSlider('pump', 'pump-range', 'pump-num', (v) => send(P.OP.PUMP, P.args.x10(v), `bomba a ${v} %`));
    bindSlider('valve', 'valve-range', 'valve-num', (v) => {
        const modo = Number($('valve-mode').value);
        send(P.OP.VALVE, P.args.valve(modo, v), modo === 0 ? `válvula a ${v} % sellado` : `válvula a duty eléctrico ${v} %`);
    });
    $('valve-mode').addEventListener('change', () => { editing.valve = false; renderAct(); });

    // ============================================================ Estado
    function onStatus(s) {
        lastStatus = s;
        lastStatusAt = Date.now();
        refresh();
    }

    const pct = (x10) => (x10 / 10).toFixed(1) + ' %';

    function dur(s) {
        if (s < 60) return `${s} s`;
        if (s < 3600) return `${Math.floor(s / 60)} min ${s % 60} s`;
        return `${Math.floor(s / 3600)} h ${Math.floor(s / 60) % 60} min`;
    }

    function chips(el, list) {
        el.textContent = '';
        for (const [cls, txt] of list) {
            const c = document.createElement('span');
            c.className = 'chip' + (cls ? ' ' + cls : '');
            c.textContent = txt;
            el.appendChild(c);
        }
    }

    function estBadge(el, b) {
        el.textContent = b ? P.EST_TXT[b.estado] || '?' : '--';
        el.className = 'badge est ' + (!b ? '' : b.estado === P.EST.ENCENDIDA ? 'on' : b.estado === P.EST.FALLA ? 'off' : '');
    }

    function renderAlim() {
        const a = lastStatus && lastStatus.blocks.alim;
        estBadge($('alim-est'), a);
        const set = (id, on) => {
            $(id).textContent = !a ? '--' : on ? 'Encendido' : 'Apagado';
            $(id).classList.toggle('is-on', !!(a && on));
        };
        set('sw-vcc', a && a.vcc);
        set('sw-div', a && a.div);
        set('sw-rail', a && a.riel);
        $('vcc-when').textContent = a && a.vcc ? 'encendido hace ' + dur(a.vcc_s) : '';
        $('div-when').textContent = a && a.div ? 'encendido' : '';
        $('rail-when').textContent = a && a.riel ? 'encendido hace ' + dur(a.riel_s) : '';
        const ind = [];
        if (a && (a.ind & P.IND.ALIM_I2C_ERR)) ind.push(['bad', 'el bus I2C no se pudo suspender al cortar VCC']);
        if (a && (a.ind & P.IND.ALIM_SPI_ERR)) ind.push(['bad', 'el SPI de la microSD no se pudo suspender al cortar VCC']);
        chips($('alim-ind'), ind);
    }

    function renderAct() {
        const t = lastStatus && lastStatus.blocks.act;
        estBadge($('act-est'), t);
        $('pump-now').textContent = t ? pct(t.bomba_x10) : '--';
        $('valve-seal').textContent = t ? pct(t.sello_x10) : '--';
        $('valve-duty').textContent = t ? pct(t.duty_valv_x10) : '--';
        if (t) {
            const pol = (p) => (p ? 'invertida' : 'normal');
            $('valve-cfg').textContent = `Lógica ${t.logica ? 'NC (energizada = abierta)' : 'NA (energizada = sellada)'} · ` +
                `bomba ${Number(t.hz_bomba.toPrecision(6))} Hz ${pol(t.pol_bomba)} · válvula ${Number(t.hz_valv.toPrecision(6))} Hz ${pol(t.pol_valv)}`;
            if (!editing.pump) {
                $('pump-range').value = String(t.bomba_x10 / 10);
                $('pump-num').value = String(t.bomba_x10 / 10);
            }
            if (!editing.valve) {
                const v = (Number($('valve-mode').value) === 0 ? t.sello_x10 : t.duty_valv_x10) / 10;
                $('valve-range').value = String(v);
                $('valve-num').value = String(v);
            }
        }
        const ind = [];
        if (t && (t.ind & P.IND.ACT_SIN_RIEL)) ind.push(['', 'duty > 0 con el riel apagado (sin energía no se mueve nada)']);
        if (t && (t.ind & P.IND.ACT_PWM_ERR)) ind.push(['bad', 'el driver PWM rechazó el último valor (ver consola)']);
        if (t && (t.ind & P.IND.ACT_VACIANDO)) ind.push(['acc', `vaciando: el riel se corta en ${(t.vaciado_ms / 1000).toFixed(1)} s`]);
        chips($('act-ind'), ind);
    }

    function renderSys() {
        const s = lastStatus && lastStatus.blocks.sys;
        $('sys-fw').textContent = sysInfo ? `${sysInfo.fw} · ${sysInfo.build} · protocolo ${sysInfo.proto}` : '--';
        $('sys-reset').textContent = s ? P.resetCauseText(s.reset_cause) : '--';
        $('sys-up').textContent = s ? dur(s.uptime_s) : '--';
        $('sys-ka').textContent = !s ? '--' : s.ka_edad_ms === 0xFFFF ? 'ninguno en esta conexión' : `último hace ${s.ka_edad_ms} ms`;
        $('sys-loss').textContent = s ? String(s.perdidas) : '--';
        if (s && s.ult_tipo !== P.PERDIDA.NINGUNA) {
            const acc = s.ult_accion === P.ACCION_NINGUNA ? 'no había actuadores activos' : 'se aplicó «' + P.POLITICA_TXT[s.ult_accion] + '»';
            $('sys-last').textContent = `${P.PERDIDA_TXT[s.ult_tipo]}, hace ${dur(Math.max(0, s.uptime_s - s.ult_t_s))}: ${acc}`;
        } else {
            $('sys-last').textContent = s ? 'ninguna' : '--';
        }
        const ind = [];
        if (s && (s.ind & P.IND.SYS_SIN_KEEPALIVE)) ind.push(['bad', 'actuadores activos sin keepalive del dashboard']);
        if (s && (s.ind & P.IND.SYS_LOG_PERDIDO)) ind.push(['', `${s.log_perdidas} líneas de log descartadas (enlace lento)`]);
        chips($('sys-ind'), ind);
    }

    function renderIo() {
        const b = lastStatus && lastStatus.blocks.io;
        $('sw1-dot').classList.toggle('on', !!(b && b.sw1));
        $('sw2-dot').classList.toggle('on', !!(b && b.sw2));
        $('sw1-n').textContent = b ? String(b.pulsos_sw1) : '--';
        $('sw2-n').textContent = b ? String(b.pulsos_sw2) : '--';
    }

    // ============================================================ Interfaz: LED rojo y buzzer
    $('sw-led').addEventListener('click', async () => {
        const u = lastStatus && lastStatus.blocks.ui;
        const on = !(u && u.led);
        $('sw-led').disabled = true;
        await send(P.OP.LED_ROJO, P.args.onoff(on), `LED rojo: ${on ? 'encender' : 'apagar'}`);
        $('sw-led').disabled = false;
    });
    $('bz-on').addEventListener('click', () => {
        const hz = Number($('bz-hz').value);
        const ms = Number($('bz-ms').value);
        if (!(hz >= 20 && hz <= 20000) || !(ms >= 0 && ms <= 60000)) { addLog('dash', 2, 'Buzzer: frecuencia 20..20000 Hz y duración 0..60000 ms'); return; }
        send(P.OP.BUZZER, P.args.buzzer(hz, ms), `buzzer a ${hz} Hz ${ms ? `por ${ms} ms` : 'continuo'}`);
    });
    $('bz-off').addEventListener('click', () => send(P.OP.BUZZER, P.args.buzzer(0, 0), 'buzzer en silencio'));
    for (const b of document.querySelectorAll('.quick[data-target="bz"] button')) {
        b.addEventListener('click', () => { $('bz-hz').value = b.dataset.v; $('bz-on').click(); });
    }

    function renderUi() {
        const u = lastStatus && lastStatus.blocks.ui;
        estBadge($('ui-est'), u);
        $('sw-led').textContent = !u ? '--' : u.led ? 'Encendido' : 'Apagado';
        $('sw-led').classList.toggle('is-on', !!(u && u.led));
        $('bz-now').textContent = !u ? '--' : !u.buzzer_hz ? 'en silencio'
            : `${u.buzzer_hz} Hz ${u.buzzer_ms === 0xFFFF ? '(continuo)' : `(${(u.buzzer_ms / 1000).toFixed(1)} s)`}`;
        chips($('ui-ind'), u && (u.ind & P.IND.UI_PWM_ERR) ? [['bad', 'el PWM del buzzer rechazó la frecuencia']] : []);
    }

    // ============================================================ Bus I2C
    const hex2 = (n) => '0x' + n.toString(16).toUpperCase().padStart(2, '0');
    let lastScan = null;

    const inflight = new Set();
    async function withBtn(id, fn) {
        $(id).disabled = true;
        inflight.add(id);
        try { await fn(); } finally { inflight.delete(id); $(id).disabled = false; }
    }

    $('i2c-scan').addEventListener('click', () => withBtn('i2c-scan', async () => {
        const r = await send(P.OP.I2C_SCAN, null, 'escaneo del bus I2C');
        if (r.rc !== P.RC.OK) { lastScan = null; renderI2c(); return; }
        lastScan = P.decodeScan(r.data).dirs;
        addLog('dash', 3, `I2C: ${lastScan.length ? lastScan.map((a) => `${hex2(a)}${P.I2C_NOMBRES[a] ? ' ' + P.I2C_NOMBRES[a] : ''}`).join(', ') : 'ningún dispositivo'}`);
        renderI2c();
    }));
    $('i2c-recover').addEventListener('click', () => withBtn('i2c-recover', () => send(P.OP.I2C_RECOVER, null, 'recuperación del bus I2C')));

    const LIN_TXT = ['medir líneas I2C', 'soltar pines I2C y medir', 'reconectar pines I2C al TWIM'];
    async function lineas(modo, id) {
        const r = await send(P.OP.I2C_LINEAS, P.args.u8(modo), LIN_TXT[modo]);
        if (r.rc !== P.RC.OK) { $('lin-out').textContent = `sin medición (${P.RC_TXT[r.rc] || r.rc})`; return; }
        const m = P.decodeLineas(r.data);
        const pc = (pm) => (pm / 10).toFixed(1);
        const txt = `${m.conectado ? 'pines en el TWIM' : 'pines SUELTOS'} · SDA ${pc(m.sda_alto_pm)} % alto, ${m.sda_cambios} cambios` +
            ` · SCL ${pc(m.scl_alto_pm)} % alto, ${m.scl_cambios} cambios · ${m.muestras} muestras en ${m.ms} ms`;
        $('lin-out').textContent = txt;
        addLog('dash', 3, `Líneas I2C: ${txt}`);
    }
    $('lin-medir').addEventListener('click', () => withBtn('lin-medir', () => lineas(P.LIN.MEDIR)));
    $('lin-soltar').addEventListener('click', () => withBtn('lin-soltar', () => lineas(P.LIN.SOLTAR)));
    $('lin-reconectar').addEventListener('click', () => withBtn('lin-reconectar', () => lineas(P.LIN.RECONECTAR)));

    async function readBatt(quiet) {
        const r = await send(P.OP.BATT_READ, null, 'lectura de batería', { quiet });
        if (r.rc !== P.RC.OK) { $('batt-out').textContent = `sin lectura (${P.RC_TXT[r.rc] || r.rc})`; return; }
        const b = P.decodeBatt(r.data);
        $('batt-out').textContent = `pack ${b.v_pack.toFixed(3)} V · pin ${b.v_pin.toFixed(4)} V · crudo ${b.crudo} · config 0x${b.config.toString(16).toUpperCase()}`;
    }
    $('batt-read').addEventListener('click', () => withBtn('batt-read', () => readBatt(false)));
    setInterval(() => { if ($('batt-auto').checked && holterUp) readBatt(true); }, 2000);

    const DIAS = ['', 'lunes', 'martes', 'miércoles', 'jueves', 'viernes', 'sábado', 'domingo'];
    function showRtc(r) {
        const t = P.decodeRtc(r.data);
        const f = `${t.anio}-${two(t.mes)}-${two(t.dia)} ${two(t.hora)}:${two(t.min)}:${two(t.seg)}`;
        $('rtc-out').textContent = `${f} (${DIAS[t.dia_sem] || 'día ' + t.dia_sem}) · ${(t.temp_x100 / 100).toFixed(2)} °C` +
            ` · ${t.osf ? 'OSF = 1: el oscilador se detuvo, hora no confiable' : 'OSF = 0'} · control 0x${t.control.toString(16)} status 0x${t.status.toString(16)}`;
        const d = new Date(t.anio, t.mes - 1, t.dia, t.hora, t.min, t.seg);
        const diff = Math.round((d - new Date()) / 1000);
        if (Math.abs(diff) <= 86400 * 365) $('rtc-out').textContent += ` · diferencia con este equipo: ${diff >= 0 ? '+' : ''}${diff} s`;
    }
    $('rtc-read').addEventListener('click', () => withBtn('rtc-read', async () => {
        const r = await send(P.OP.RTC_READ, null, 'lectura del RTC');
        if (r.rc === P.RC.OK) showRtc(r); else $('rtc-out').textContent = 'sin lectura';
    }));
    $('rtc-set').addEventListener('click', () => withBtn('rtc-set', async () => {
        const d = P.rtcFromDate(new Date());
        const r = await send(P.OP.RTC_SET, P.args.rtcSet(d), `RTC a ${d.anio}-${two(d.mes)}-${two(d.dia)} ${two(d.hora)}:${two(d.min)}:${two(d.seg)}`);
        if (r.rc === P.RC.OK) showRtc(r);
    }));

    $('imu-read').addEventListener('click', () => withBtn('imu-read', async () => {
        const r = await send(P.OP.IMU_READ, null, 'lectura del IMU');
        if (r.rc !== P.RC.OK) { $('imu-out').textContent = 'sin lectura'; return; }
        const m = P.decodeImu(r.data);
        const g = (v) => (v * 0.061 / 1000).toFixed(3);
        const dps = (v) => (v * 8.75 / 1000).toFixed(2);
        $('imu-out').textContent = `${hex2(m.dir)} · WHO_AM_I ${hex2(m.who)}${m.who === 0x69 ? ' (LSM6DS3)' : m.who === 0x6A ? ' (LSM6DS3TR-C)' : ' (¿otro modelo?)'}\n` +
            `acel ${g(m.ax)} ${g(m.ay)} ${g(m.az)} g · |a| ${(Math.hypot(m.ax, m.ay, m.az) * 0.061 / 1000).toFixed(3)} g\n` +
            `giro ${dps(m.gx)} ${dps(m.gy)} ${dps(m.gz)} °/s · ${(25 + m.temp / 16).toFixed(1)} °C`;
    }));

    $('oled-test').addEventListener('click', () => send(P.OP.OLED, P.args.oled(P.OLED.PRUEBA), 'OLED: pantalla de prueba'));
    $('oled-fill').addEventListener('click', () => send(P.OP.OLED, P.args.oled(P.OLED.LLENO), 'OLED: todos los píxeles'));
    $('oled-off').addEventListener('click', () => send(P.OP.OLED, P.args.oled(P.OLED.OFF), 'OLED: apagar'));
    $('oled-show').addEventListener('click', () => {
        const t = $('oled-txt').value;
        send(P.OP.OLED, P.args.oled(P.OLED.TEXTO, t), `OLED: «${t}»`);
    });

    function renderI2c() {
        const b = lastStatus && lastStatus.blocks.i2c;
        estBadge($('i2c-est'), b);
        const found = [];
        if (lastScan) {
            for (const a of lastScan) found.push(['ok', `${hex2(a)} ${P.I2C_NOMBRES[a] || 'desconocido'}`]);
            const exp = [[0x3C, 'OLED'], [0x48, 'ADS'], [0x68, 'RTC']];
            for (const [a, n] of exp) if (!lastScan.includes(a)) found.push(['bad', `falta ${hex2(a)} (${n})`]);
            if (!lastScan.includes(0x6A) && !lastScan.includes(0x6B)) found.push(['bad', 'falta el IMU (0x6A/0x6B)']);
        }
        chips($('i2c-found'), found);
        const ind = [];
        if (b && !b.bus) ind.push(['', 'bus suspendido: encender VCC']);
        if (b && b.oled) ind.push(['acc', 'OLED encendido']);
        if (b && (b.ind & P.IND.I2C_ERR)) ind.push(['bad', 'la última operación del bus falló (ver consola)']);
        if (b && (b.ind & P.IND.I2C_OSF)) ind.push(['bad', 'RTC con OSF: programar la hora']);
        chips($('i2c-ind'), ind);
    }

    // ============================================================ microSD
    const SD_OP_TXT = { [P.OP.SD_INFO]: 'información', [P.OP.SD_TEST]: 'prueba de escritura y lectura', [P.OP.SD_BIN]: '.BIN',
        [P.OP.SD_LIST]: 'lista', [P.OP.SD_BORRAR]: 'borrado' };
    const sdFail = (o) => (o && o.etapa ? ` en la etapa «${P.SD_ETAPA_TXT[o.etapa] || o.etapa}»` : '');

    // Las órdenes de la SD pueden tardar (un .BIN de 600 s): la respuesta llega al terminar, con su propio plazo.
    function sendSd(op, fill, label, timeoutMs) {
        const old = RESP_TIMEOUT_MS_REF.v;
        RESP_TIMEOUT_MS_REF.v = timeoutMs;
        const pr = send(op, fill, label);
        RESP_TIMEOUT_MS_REF.v = old;
        return pr;
    }

    $('sd-info').addEventListener('click', () => withBtn('sd-info', async () => {
        const r = await sendSd(P.OP.SD_INFO, null, 'SD: información', 15000);
        const o = P.decodeSdInfo(r.data);
        $('sd-out').textContent = r.rc === P.RC.OK
            ? `${o.sectores} sectores de ${o.bytes_sector} B (${Math.round(o.sectores * o.bytes_sector / 1048576)} MB) · FAT ${o.total_mb} MB, libres ${o.libre_mb} MB`
            : `falló${sdFail(o)}`;
    }));
    $('sd-test').addEventListener('click', () => withBtn('sd-test', async () => {
        const kb = Math.round(Number($('sd-kb').value));
        if (!(kb >= 1 && kb <= P.SD_KB_MAX)) { addLog('dash', 2, `SD: entre 1 y ${P.SD_KB_MAX} KiB`); return; }
        const r = await sendSd(P.OP.SD_TEST, P.args.u16(kb), `SD: escribir y releer ${kb} KiB`, 30000 + kb * 100);
        const o = P.decodeSdTest(r.data);
        const kbs = (ms) => (ms ? `${Math.round(kb * 1000 / ms)} KiB/s` : '--');
        $('sd-out').textContent = (r.rc === P.RC.OK ? 'OK · ' : `falló${sdFail(o)} · `) +
            `escritura ${o.ms_escritura || 0} ms (${kbs(o.ms_escritura)}) · lectura ${o.ms_lectura || 0} ms (${kbs(o.ms_lectura)})` +
            ` · ${o.distintos || 0} bytes distintos · libres ${o.libre_mb || 0} MB`;
    }));
    $('sd-bin').addEventListener('click', () => withBtn('sd-bin', async () => {
        const secs = Math.round(Number($('sd-secs').value));
        if (!(secs >= 1 && secs <= 600)) { addLog('dash', 2, 'SD: el .BIN dura entre 1 y 600 s'); return; }
        const r = await sendSd(P.OP.SD_BIN, P.args.u16(secs), `SD: grabar ${secs} s en un .BIN`, (secs + 30) * 1000);
        const o = P.decodeSdBin(r.data);
        $('sd-out').textContent = r.rc === P.RC.OK
            ? `${o.nombre}: ${o.tramas} tramas (${o.bytes} B) en ${o.ms} ms. Leerlo con: python read_holter.py ${o.nombre}`
            : `falló${sdFail(o)}${o.tramas ? ` tras ${o.tramas} tramas` : ''}`;
        if (r.rc === P.RC.OK) $('sd-list').click();
    }));
    $('sd-list').addEventListener('click', () => withBtn('sd-list', async () => {
        const r = await sendSd(P.OP.SD_LIST, null, 'SD: lista de archivos', 15000);
        const o = P.decodeSdList(r.data);
        const tb = $('sd-files');
        tb.textContent = '';
        if (r.rc !== P.RC.OK) { $('sd-out').textContent = `falló${sdFail(o)}`; return; }
        for (const f of o.archivos || []) {
            const tr = document.createElement('tr');
            const td = (t, cls) => { const e = document.createElement('td'); e.textContent = t; if (cls) e.className = cls; tr.appendChild(e); return e; };
            td(f.nombre);
            td(f.dir ? 'carpeta' : f.bytes >= 1048576 ? `${(f.bytes / 1048576).toFixed(1)} MB` : `${(f.bytes / 1024).toFixed(1)} KB`, 'num');
            const tdb = td('');
            if (!f.dir && /^BANCO/i.test(f.nombre)) {
                const b = document.createElement('button');
                b.type = 'button';
                b.textContent = 'Borrar';
                b.addEventListener('click', async () => {
                    const rb = await sendSd(P.OP.SD_BORRAR, P.args.name(f.nombre), `SD: borrar ${f.nombre}`, 15000);
                    if (rb.rc === P.RC.OK) $('sd-list').click();
                });
                tdb.appendChild(b);
            }
            tb.appendChild(tr);
        }
        if (!(o.archivos || []).length) $('sd-out').textContent = 'la raíz está vacía';
    }));

    function renderSd() {
        const b = lastStatus && lastStatus.blocks.sd;
        estBadge($('sd-est'), b);
        if (b && b.estado === P.EST.OK) $('sd-est').className = 'badge est on';
        const ind = [];
        if (b && b.ocupada) ind.push(['acc', 'trabajando…']);
        else if (b && b.ult_op) {
            ind.push([b.ult_errno ? 'bad' : 'ok', `última: ${SD_OP_TXT[b.ult_op] || b.ult_op} ${b.ult_errno ? `falló (errno ${b.ult_errno})${b.ult_etapa ? ` en «${P.SD_ETAPA_TXT[b.ult_etapa]}»` : ''}` : 'OK'} en ${b.ult_ms} ms`]);
        }
        chips($('sd-ind'), ind);
    }

    // ============================================================ Señales analógicas
    const WIN_S = 6;                 // ventana visible
    const KEEP_S = 60;               // lo que se guarda para el CSV
    const SIG_KEYS = ['ecg', 'pdc', 'pac', 'ecgf', 'ecgr'];
    const sig = { fs: 0, mask: 0, t0: 0, n: 0, ecg: [], pdc: [], pac: [], ecgf: [], ecgr: [], lastSeq: null, lost: 0 };
    const sigReset = (fs, mask) => Object.assign(sig, { fs, mask, n: 0, ecg: [], pdc: [], pac: [], ecgf: [], ecgr: [], lastSeq: null, lost: 0 });
    // Con el ECG a 250 Hz se piden también los canales que calcula el análisis de producción.
    const conAnalisis = (fs, mask) => ((mask & P.SEN.ECG) && fs === P.SEN.ECG_FS ? mask | P.SEN.ECGF | P.SEN.ECGR : mask);

    function senMaskUi() {
        return ($('sen-ecg').checked ? P.SEN.ECG : 0) | ($('sen-pdc').checked ? P.SEN.PDC : 0) | ($('sen-pac').checked ? P.SEN.PAC : 0);
    }
    $('sen-start').addEventListener('click', () => withBtn('sen-start', async () => {
        const fs = Number($('sen-fs').value);
        const mask = conAnalisis(fs, senMaskUi());
        if (!mask) { addLog('dash', 2, 'Señales: elegir al menos un canal'); return; }
        const r = await send(P.OP.SEN_START, P.args.senStart(fs, mask), `señales a ${fs} Hz`);
        if (r.rc === P.RC.OK) {
            const o = P.decodeSenStart(r.data);
            sigReset(o.fs, o.mask);
        }
    }));
    $('ecg-start').addEventListener('click', () => withBtn('ecg-start', async () => {
        const mask = P.SEN.ECG | P.SEN.ECGF | P.SEN.ECGR;
        const r = await send(P.OP.SEN_START, P.args.senStart(P.SEN.ECG_FS, mask), 'ECG a 250 Hz con análisis');
        if (r.rc === P.RC.OK) { const o = P.decodeSenStart(r.data); sigReset(o.fs, o.mask); }
    }));
    $('ecg-stop').addEventListener('click', () => send(P.OP.SEN_STOP, null, 'detener señales'));
    $('sen-stop').addEventListener('click', () => send(P.OP.SEN_STOP, null, 'detener señales'));
    $('prs-cero').addEventListener('click', async () => {
        const r = await send(P.OP.PRS_CERO, null, 'cero de presión');
        if (r.rc === P.RC.OK) {
            const v = P.decodeF32(r.data);
            const d = params.get(40);
            if (d) { d.valor = v; syncRow(40); renderCfg(); }
            addLog('dash', 3, `Cero de presión = ${v.toFixed(1)} mV`);
        } else if (r.rc === P.RC.TIMEOUT) {
            addLog('dash', 2, 'Cero de presión: hace falta el canal de presión DC corriendo');
        }
    });

    function onStream(m) {
        if (m.tipo !== P.STREAM_SEN) return;
        if (m.fs !== sig.fs || m.mask !== sig.mask) sigReset(m.fs, m.mask);
        if (sig.lastSeq !== null) {
            const gap = (m.seq - sig.lastSeq - 1 + 65536) % 65536;
            if (gap > 0 && gap < 1000) sig.lost += gap;
        }
        sig.lastSeq = m.seq;
        const keep = sig.fs * KEEP_S;
        for (const k of SIG_KEYS) {
            const v = m.ch[k];
            if (!v) continue;
            if (k === 'ecgr') for (const c of v) sig[k].push(c);
            else if (k === 'ecgf') for (const c of v) sig[k].push(P.codeToMv(c - P.ECG_F_CENTRO));
            else for (const c of v) sig[k].push(P.codeToMv(c));
            if (sig[k].length > keep) sig[k].splice(0, sig[k].length - keep);
        }
        sig.n += m.n;
    }

    const mmhgOf = (mv) => {
        const z = params.get(40);
        const sl = params.get(41);
        return (mv - (z ? z.valor : 80)) / (sl ? sl.valor : 1.4211);
    };

    // marks (opcional): marcas de onda R alineadas con data (0 = nada, k = el cruce fue k-1 muestras antes).
    function drawPlot(id, data, fmt, marks) {
        const cv = $(id);
        if (cv.ctx2d === undefined) {
            try { cv.ctx2d = (cv.getContext && cv.getContext('2d')) || null; } catch (e) { cv.ctx2d = null; }
        }
        const ctx = cv.ctx2d;
        if (!ctx) return;
        const W = cv.width;
        const H = cv.height;
        const css = getComputedStyle(document.body);
        ctx.clearRect(0, 0, W, H);
        const n = Math.min(data.length, Math.max(1, sig.fs * WIN_S));
        if (n < 2) {
            ctx.fillStyle = css.color;
            ctx.font = '12px system-ui';
            ctx.fillText('sin datos', 8, 18);
            return;
        }
        const d = data.slice(data.length - n);
        let lo = Infinity;
        let hi = -Infinity;
        for (const v of d) { if (v < lo) lo = v; if (v > hi) hi = v; }
        if (hi - lo < 1e-6) { hi += 1; lo -= 1; }
        const pad = (hi - lo) * 0.1;
        lo -= pad; hi += pad;
        ctx.strokeStyle = css.getPropertyValue('--acc') || '#2f6fdb';
        ctx.lineWidth = 1.2;
        ctx.beginPath();
        for (let i = 0; i < n; i++) {
            const x = (i / (sig.fs * WIN_S - 1)) * (W - 1);
            const y = H - 1 - ((d[i] - lo) / (hi - lo)) * (H - 2);
            if (i === 0) ctx.moveTo(x, y); else ctx.lineTo(x, y);
        }
        ctx.stroke();
        if (marks && marks.length === data.length) {
            const mk = marks.slice(marks.length - n);
            ctx.strokeStyle = '#d33';
            ctx.lineWidth = 1.5;
            for (let i = 0; i < n; i++) {
                if (!mk[i]) continue;
                const j = i - (mk[i] - 1);
                if (j < 0) continue;
                const x = (j / (sig.fs * WIN_S - 1)) * (W - 1);
                ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, H); ctx.stroke();
            }
        }
        ctx.fillStyle = css.color;
        ctx.font = '11px system-ui';
        ctx.fillText(fmt(hi), 4, 12);
        ctx.fillText(fmt(lo), 4, H - 4);
    }

    function drawPlots() {
        drawPlot('plot-ecg', sig.ecg, (v) => `${v.toFixed(0)} mV`);
        drawPlot('plot-pdc', sig.pdc.map(mmhgOf), (v) => `${v.toFixed(1)} mmHg`);
        drawPlot('plot-pac', sig.pac, (v) => `${v.toFixed(0)} mV`);
        drawPlot('plot-ecgf', sig.ecgf, (v) => `${v.toFixed(2)} mV`, sig.ecgr);
    }
    setInterval(drawPlots, 150);

    $('sen-csv').addEventListener('click', () => {
        const keys = SIG_KEYS.filter((k) => sig[k].length);
        if (!keys.length) { addLog('dash', 2, 'No hay señales para descargar'); return; }
        const n = Math.min(...keys.map((k) => sig[k].length));
        const COL = { ecg: 'ecg_mV', pdc: 'pdc_mV,pdc_mmHg', pac: 'pac_mV', ecgf: 'ecg_filtrado_mV', ecgr: 'marca_R' };
        const head = ['t_s'].concat(keys.map((k) => COL[k])).join(',');
        const lines = [head];
        for (let i = 0; i < n; i++) {
            const row = [(i / sig.fs).toFixed(4)];
            for (const k of keys) {
                const v = sig[k][sig[k].length - n + i];
                row.push(k === 'ecgr' ? String(v) : k === 'ecgf' ? v.toFixed(4) : v.toFixed(2));
                if (k === 'pdc') row.push(mmhgOf(v).toFixed(2));
            }
            lines.push(row.join(','));
        }
        download(`banco_senales_${stamp()}.csv`, 'text/csv', lines.join('\n') + '\n');
    });

    function renderSen() {
        const b = lastStatus && lastStatus.blocks.sen;
        estBadge($('sen-est'), b);
        const dot = (id, off) => { $(id).classList.toggle('bad', !!off); $(id).classList.toggle('on', b ? !off : false); };
        dot('lo-mas', b && b.lo_mas);
        dot('lo-menos', b && b.lo_menos);
        const on = (bit) => b && b.corriendo && (b.mask & bit);
        $('sen-ecg-mv').textContent = on(P.SEN.ECG) ? `${b.ecg_mv} mV` : '--';
        $('sen-pdc-mv').textContent = on(P.SEN.PDC) ? `${b.pdc_mv} mV` : '--';
        $('sen-mmhg').textContent = on(P.SEN.PDC) ? `${(b.mmhg_x10 / 10).toFixed(1)} mmHg` : '--';
        $('sen-pac-mv').textContent = on(P.SEN.PAC) ? `${b.pac_mv} mV` : '--';
        const ind = [];
        if (b && b.corriendo) ind.push(['acc', `${b.fs} Hz: ${[1, 2, 4, 8, 16].filter((x) => b.mask & x).map((x) => P.SEN_TXT[x]).join(', ')}`]);
        if (b && (b.ind & P.IND.SEN_LEADOFF)) ind.push(['bad', `electrodo suelto (${[b.lo_mas ? 'LO+' : '', b.lo_menos ? 'LO−' : ''].filter(Boolean).join(' y ')})`]);
        if (b && (b.ind & P.IND.SEN_SAT)) ind.push(['bad', 'algún canal en el tope del ADC']);
        if (b && (b.ind & P.IND.SEN_ADC_ERR)) ind.push(['bad', 'el SAADC no terminó una conversión']);
        if (b && b.perdidos) ind.push(['', `${b.perdidos} mensajes no enviados por el Holter (enlace lento)`]);
        if (sig.lost) ind.push(['', `${sig.lost} mensajes perdidos en el camino`]);
        chips($('sen-ind'), ind);
    }

    function renderEcg() {
        const e = lastStatus && lastStatus.blocks.ecg;
        const s = lastStatus && lastStatus.blocks.sen;
        estBadge($('ecg-est'), e);
        const dot = (id, off) => { $(id).classList.toggle('bad', !!off); $(id).classList.toggle('on', s ? !off : false); };
        dot('ecg-lo-mas', s && s.lo_mas);
        dot('ecg-lo-menos', s && s.lo_menos);
        const on = e && e.activo;
        $('ecg-fc').textContent = on && e.fc_lpm ? `${e.fc_lpm} lpm` : '--';
        $('ecg-lat').textContent = on ? String(e.latidos) : '--';
        $('ecg-rr').textContent = on && e.rr_ms ? `${e.rr_ms} ms` : '--';
        $('ecg-snr').textContent = on && e.snr_x10 ? (e.snr_x10 / 10).toFixed(1) : '--';
        $('ecg-amp').textContent = on ? `${(e.amp_uv / 1000).toFixed(e.amp_uv < 10000 ? 2 : 0)} mV` : '--';
        const ind = [];
        if (!e) ind.push(['', 'este firmware no trae el análisis de ECG']);
        else if (!on) ind.push(['', s && s.corriendo && (s.mask & P.SEN.ECG) ? `sin análisis: el ECG corre a ${s.fs} Hz (solo a 250 Hz)` : 'detenido']);
        else {
            const F = P.ECG_F;
            if (e.flags & F.LEADOFF) ind.push(['bad', 'electrodo suelto: análisis en pausa']);
            if (e.flags & F.SAT) ind.push(['bad', 'ADC saturado (sostenido): análisis en pausa']);
            if (e.flags & F.APRENDE) ind.push(['acc', 'aprendiendo (2 s sin detecciones)']);
            if (e.flags & F.RUIDO) ind.push(['bad', `ruido: QRS/ruido ${(e.snr_x10 / 10).toFixed(1)} < 6 (producción levantaría mala calidad si dura 10 s)`]);
            if (e.flags & F.SALTO) ind.push(['', 'salto brusco de nivel: filtros y detector reiniciados']);
            if (e.rechazos) ind.push(['', `${e.rechazos} R-R descartados (anómalos)`]);
            if (!e.fc_lpm && !(e.flags & (F.LEADOFF | F.SAT | F.APRENDE))) ind.push(['', 'sin FC todavía (hacen falta 4 latidos)']);
            if (e.fc_lpm) ind.push(['ok', `FC ${e.fc_lpm} lpm (mediana de 5 R-R)`]);
        }
        chips($('ecg-ind'), ind);
    }

    function renderUnknown() {
        const u = lastStatus ? lastStatus.unknown : [];
        chips($('unknown'), u.map((x) => ['acc', `etapa 0x${x.etapa.toString(16)} (firmware más nuevo): ${P.EST_TXT[x.estado] || x.estado}, ind 0x${x.ind.toString(16)}`]));
    }

    function renderBadges() {
        const bn = $('b-nodo');
        bn.textContent = wsOpen ? (SIM ? 'Nodo: SIMULADO' : `Nodo: conectado${nodo ? ` (${nodo.clientes} pestaña${nodo.clientes === 1 ? '' : 's'})` : ''}`) : 'Nodo: sin conexión';
        bn.className = 'badge ' + (wsOpen ? 'on' : 'off');
        const bh = $('b-holter');
        if (holterUp && nodo) {
            bh.textContent = `Holter: enlazado · ${nodo.rssi !== null ? nodo.rssi + ' dBm' : 'RSSI --'} · MTU ${nodo.mtu}`;
            bh.className = 'badge ' + (nodo.rssi !== null && nodo.rssi < -85 ? 'mid' : 'on');
        } else {
            bh.textContent = wsOpen ? 'Holter: buscando «Holter-BANCO»' : 'Holter: --';
            bh.className = 'badge off';
        }
    }

    function renderAviso() {
        const el = $('aviso');
        let txt = '';
        let bad = false;
        const age = Date.now() - lastStatusAt;
        if (!wsOpen) txt = 'Sin conexión con el Nodo de banco (AP «banco_g2», http://192.168.4.1). Reintentando…';
        else if (!holterUp) txt = 'El Nodo no encuentra al Holter de banco: ¿está grabado el firmware de banco (banco.conf) y encendido?';
        else if (!lastStatus || age > STALE_MS) txt = `Sin estado del Holter hace ${Math.round(age / 1000)} s.`;
        const s = lastStatus && lastStatus.blocks.sys;
        if (!txt && s && (s.ind & P.IND.SYS_SIN_KEEPALIVE)) {
            txt = 'El Holter no recibe el keepalive de este dashboard y tiene actuadores activos.';
            bad = true;
        }
        el.textContent = txt;
        el.classList.toggle('hidden', !txt);
        el.classList.toggle('bad', bad);
    }

    function refresh() {
        const stale = !lastStatus || Date.now() - lastStatusAt > STALE_MS;
        for (const id of ['c-alim', 'c-sys', 'c-act', 'c-io', 'c-i2c', 'c-sd', 'c-sen']) $(id).classList.toggle('stale', stale);
        renderBadges();
        renderAlim();
        renderAct();
        renderSys();
        renderIo();
        renderUi();
        renderI2c();
        renderSd();
        renderSen();
        renderEcg();
        renderUnknown();
        renderAviso();
    }
    setInterval(refresh, 500);

    // ============================================================ Arranque
    refresh();
    renderCfg();
    if (SIM) {
        const sc = document.createElement('script');
        sc.src = '/banco_sim.js';
        sc.onload = connect;
        document.head.appendChild(sc);
    } else {
        connect();
    }
})();
