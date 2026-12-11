// ============================================================
//  Dashboard del Cuidador — lógica de frontend
//
//  - WebSocket en /ws: recibe telemetría cada ~200 ms
//    (Task_WS_Broadcaster) y actualiza el dashboard sin
//    recargar la página (Sección 5 del documento). El formato del mensaje
//    está documentado en src/telemetry_json.h.
//  - ECG: cada mensaje trae las muestras NUEVAS (puede ir vacío). Se
//    acumulan con push() y se recorta lo más viejo con splice(); se redibuja
//    con requestAnimationFrame al llegar cada mensaje (5 Hz), así que la traza
//    avanza por bloques de ~200 ms y no de forma continua.
//  - Monitoreo: "Iniciar monitoreo" envía la hora local del navegador; el
//    Holter energiza sus periféricos y la programa en su RTC. No hay
//    sincronización manual: el resultado se informa junto al botón.
//  - Alarmas: nombres, unidades y rangos de umbral vienen de GET /api/alarms
//    (tabla única del Nodo, src/alarm_table.cpp); aquí no se duplican.
//  - El PIN del Modo Técnico se valida en el ESP32 (POST /api/pin y
//    /api/threshold); aquí solo se recolecta y reenvía. Los umbrales no se
//    muestran hasta que el Nodo acepta el PIN.
//  - Sin Holter, o con el Holter en reposo, el Nodo envía null en los
//    valores: se muestra "--" y los indicadores quedan neutros.
//  - Presión: mientras el Holter mide (nibp_measuring) PAS/PAD/PAM van en "--" y se
//    avisa "midiendo…". Al terminar el ciclo, nibp_last_valid dice si fue válido; el
//    Nodo no tiene reloj, así que la hora de esa lectura es la del navegador en el
//    flanco de bajada de nibp_measuring.
//  - Alarmas: tras un ACK el Nodo quita la alarma del banner y el Holter no la
//    repite mientras siga activa; por eso lo que sigue activo según fault/electrode
//    se muestra aparte como "confirmada, sigue activa".
//  - Registro (holter_db.js + record.js): el ECG y la presión del monitor de arriba
//    son SOLO en vivo. Todo lo que el Holter graba en la SD se copia aparte, con
//    prioridad baja, a este navegador (IndexedDB) mientras la página está abierta:
//    los mensajes binarios del WebSocket traen las tramas y holterSync decide qué
//    falta pedir (POST /api/sync). Primero llegan la presión y los eventos, después
//    el ECG. La sección "Registro de la sesión", bajo el monitor, los muestra.
//  - Presentación clínica: barra de alarmas roja (fisiológica: FC y presión) o ámbar
//    (técnica), FC en verde y PANI en cian con los límites de alarma, hora y tiempo
//    de monitoreo en la barra superior.
// ============================================================

// ------------------------------------------------------------
//  Tema día/noche. Auto = el del sistema; el botón alterna Auto → Día → Noche y lo recuerda en este
//  navegador. Los gráficos (canvas) leen sus colores de las variables CSS (--ecg, --c-paper1...).
// ------------------------------------------------------------
function cssVar(name, fallback) {
    try {
        const v = getComputedStyle(document.documentElement).getPropertyValue(name).trim();
        return v || fallback;
    } catch (_) { return fallback; }
}
window.holterCssVar = cssVar;

(function initTheme() {
    const btn = document.getElementById('theme-btn');
    const root = document.documentElement;
    const LABEL = { auto: 'Auto', light: 'Día', dark: 'Noche' };
    let mode = root.getAttribute('data-theme') || 'auto';
    const apply = () => {
        if (mode === 'auto') root.removeAttribute('data-theme'); else root.setAttribute('data-theme', mode);
        if (btn) btn.textContent = LABEL[mode];
        try { if (mode === 'auto') localStorage.removeItem('holter-theme'); else localStorage.setItem('holter-theme', mode); } catch (_) { /* sin almacenamiento */ }
        window.dispatchEvent(new Event('holter-theme'));
    };
    if (btn) {
        btn.textContent = LABEL[mode];
        btn.addEventListener('click', () => { mode = mode === 'auto' ? 'light' : (mode === 'light' ? 'dark' : 'auto'); apply(); });
    }
    try {
        const mq = window.matchMedia('(prefers-color-scheme: light)');
        if (mq && mq.addEventListener) mq.addEventListener('change', () => { if (mode === 'auto') window.dispatchEvent(new Event('holter-theme')); });
    } catch (_) { /* sin matchMedia */ }
    window.addEventListener('holter-theme', () => { if (typeof scheduleRedraw === 'function') scheduleRedraw(); });
}());

// El ECG llega a 250 Hz (Fast_Telemetry: 50 muestras por paquete, 5 Hz): 1250 puntos = 5 s visibles.
const MAX_POINTS = 1250;
let ecgBuffer = [];          // muestras u16; null = corte de línea (hueco en la señal)
let ecgBreakPending = true;  // el próximo bloque de muestras empieza una línea nueva
let techPin = null;

// Último estado conocido del Holter (de los mensajes del WebSocket).
let lastData = null;
let state = { connected: false, session: null, settling: false };

// ------------------------------------------------------------
//  Elementos del DOM
// ------------------------------------------------------------
const $ = (id) => document.getElementById(id);

const connBadge   = $('conn-badge');
const alarmBanner = $('alarm-banner');
const alarmText   = $('alarm-text');
const alarmAckBtn = $('alarm-ack-btn');
const ackStatus   = $('ack-status');
const chartMsg    = $('chart-msg');
const alarmConfirmed = $('alarm-confirmed');
const nibpNote    = $('nibp-note');

const vHr   = $('v-hr');
const vSbp  = $('v-sbp');
const vDbp  = $('v-dbp');
const vMap  = $('v-map');
const vBatt = $('v-batt');
const battBar = $('batt-bar');
const hrTile  = document.querySelector('.tile-hr');
const hrLimits = $('hr-limits');
const bpLimits = $('bp-limits');
const alarmTag = $('alarm-tag');
const hdrSession = $('hdr-session');
const hdrClock = $('hdr-clock');

const icElectrode = $('ic-electrode');
const icPump      = $('ic-pump');
const icValve     = $('ic-valve');
const icFault     = $('ic-fault');
const icSd        = $('ic-sd');

// ------------------------------------------------------------
//  Qué electrodo se soltó. El Holter lo distingue (electrode: bit 0 = LO+ del AD8232, el electrodo de la
//  entrada +IN; bit 1 = LO-, el de -IN) y el Nodo lo publica como un número 0..3. Se nombra SOLO mientras
//  llega ese dato por la telemetría (electrode es number); sin dato vigente (null: sin Holter, Reposo,
//  telemetría vencida o WebSocket caído) todo queda como siempre: "Electrodos" y el nombre genérico de la
//  alarma. El electrodo de referencia (pierna derecha) no tiene detección propia en el AD8232.
// ------------------------------------------------------------
let liveElectrode = null;

function leadOffWhich(e) {
    if (typeof e !== 'number' || e === 0) return '';
    const p = (e & 1) !== 0, m = (e & 2) !== 0;
    return (p && m) ? '+ y −' : (p ? '+' : (m ? '−' : ''));
}

function electrodeLabel(e) {
    const w = leadOffWhich(e);
    if (!w) return 'Electrodos';
    return w === '+ y −' ? 'Electrodos + y − sueltos' : `Electrodo ${w} suelto`;
}

function updateElectrodeIcon(e) {
    liveElectrode = (typeof e === 'number') ? e : null;
    icElectrode.textContent = electrodeLabel(liveElectrode);
    icElectrode.title = leadOffWhich(liveElectrode)
        ? 'Lead-off informado por el Holter: + = entrada +IN del AD8232 (LO+), − = entrada −IN (LO−)'
        : '';
}

// Nombre de una alarma en el banner: para la de electrodo suelto agrega cuál, si el dato está vigente.
function alarmLabel(code) {
    const w = (code === ALM_LEAD_OFF) ? leadOffWhich(liveElectrode) : '';
    return w ? `${alarmName(code)} (${w})` : alarmName(code);
}

const histStatus   = $('hist-status');
const stopHistWarn = $('stop-hist-warn');

const canvas = $('ecg-canvas');
const ctx = canvas.getContext('2d');

const sessionStartBtn = $('session-start-btn');
const sessionStopBtn  = $('session-stop-btn');
const sessionStatus   = $('session-status');
const interruptedNote = $('interrupted-notice');
const interruptedCause = $('interrupted-cause');
const stopDialog      = $('stop-dialog');

const techOpenBtn   = $('tech-open-btn');
const techDialog    = $('tech-dialog');
const techCloseBtn  = $('tech-close-btn');
const techPinForm   = $('tech-pin-form');
const techPinInput  = $('tech-pin');
const techError     = $('tech-error');
const techPanel     = $('tech-panel');
const alarmBtn      = $('alarm-btn');
const alarmList     = $('alarm-list');
const thrValueInput = $('thr-value');
const thrHint       = $('thr-hint');
const thrError      = $('thr-error');
const thrSubmitBtn  = $('thr-submit-btn');
const thrStatus     = $('thr-status');

// ------------------------------------------------------------
//  Muestra un mensaje de estado en el <p> indicado. Un 200 OK de la API solo
//  significa que el Nodo aceptó el comando; el usuario necesita ver el
//  resultado, por eso cada acción pasa por aquí. kind: ok | error | warn | info.
// ------------------------------------------------------------
function showStatus(el, message, kind) {
    if (typeof kind === 'boolean') kind = kind ? 'ok' : 'error';   // compatibilidad
    el.textContent = message;
    el.classList.remove('hidden', 'status-ok', 'status-error', 'status-warn', 'status-info');
    el.classList.add('status-' + kind);
}

let currentAlarms = [];
let redrawScheduled = false;

// ------------------------------------------------------------
//  Resultado real de los comandos al Holter.
//  Un 200 de /api/ack, /api/session o /api/threshold solo significa que el
//  Nodo aceptó el comando; el resultado final (lo que el Holter aceptó o
//  rechazó) llega por el WebSocket en "cmds" y es el que se muestra.
//
//  Espejo de src/shared_state.h (GattWriteType y CmdReason): mantener en sincronía.
// ------------------------------------------------------------
const CMD_ACK = 1, CMD_THRESHOLD = 2, CMD_SESSION = 3;

// Debe ser mayor que GATT_WRITE_MAX_AGE_MS (5 s, shared_state.h) más lo que
// tarde la escritura; si el Nodo no responde en este plazo se avisa.
const CMD_TIMEOUT_MS = 8000;

const CMD_REASON_TEXT = {
    2: 'Se perdió la conexión con el Holter antes de enviar el comando',
    3: 'El Holter rechazó el comando',
    4: 'El Holter conectado no tiene esa función',
};

let lastCmdSeq = null;   // null hasta recibir el primer mensaje (línea base)
let pending = null;      // { type, remaining, failure, done, timer }

// Espera `count` resultados del tipo `type` (p. ej. un ACK por cada alarma) y
// llama done(null) si todos salieron bien, o done(motivo) con el primer fallo
// ('timeout' si el Nodo no respondió a tiempo).
function beginPending(type, count, done) {
    cancelPending();
    pending = {
        type, done,
        remaining: count,
        failure: null,
        timer: setTimeout(() => {
            const p = pending;
            pending = null;
            if (p) p.done('timeout');
        }, CMD_TIMEOUT_MS),
    };
}

function cancelPending() {
    if (pending) {
        clearTimeout(pending.timer);
        pending = null;
    }
}

// Texto del fallo: el de la acción si el Holter rechazó (más específico),
// si no el genérico del motivo.
function failText(reason, rejectedMsg) {
    if (reason === 'timeout') return 'Sin respuesta del Holter';
    if (reason === 3 && rejectedMsg) return rejectedMsg;
    return CMD_REASON_TEXT[reason] || rejectedMsg || 'No se pudo completar el comando';
}

function onCmdResult(cmd) {
    if (!pending || pending.type !== cmd.type) return;

    if (!cmd.ok && pending.failure === null) pending.failure = cmd.reason;
    pending.remaining--;
    if (pending.remaining > 0) return;

    const p = pending;
    cancelPending();
    p.done(p.failure);
}

function handleCmdResults(data) {
    if (typeof data.cmd_seq !== 'number') return;
    if (lastCmdSeq === null) { lastCmdSeq = data.cmd_seq; return; }   // línea base

    if (Array.isArray(data.cmds)) {
        for (const cmd of data.cmds) {
            if (cmd.seq <= lastCmdSeq) continue;
            lastCmdSeq = cmd.seq;
            onCmdResult(cmd);
        }
    }
    // Resultados que el Nodo ya dejó de publicar no se pueden recuperar.
    if (data.cmd_seq > lastCmdSeq) lastCmdSeq = data.cmd_seq;
}

// Mensaje de error del Nodo ({"error": "..."}) o el de respaldo.
async function errorText(res, fallback) {
    try {
        const j = await res.json();
        if (j && j.error) return j.error;
    } catch (_) { /* cuerpo vacío o no JSON */ }
    return fallback;
}

function postJson(url, body) {
    return fetch(url, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(body),
    });
}

// ------------------------------------------------------------
//  Tabla de alarmas del Nodo (GET /api/alarms): nombres y umbrales.
// ------------------------------------------------------------
// Además de las alarmas trae los parámetros del Modo Técnico de la sección de presión (param: true): no son
// alarmas, pero se editan y se envían igual que un umbral.
let alarmTable = new Map();   // código -> { code, name, editable, unit?, min?, max?, def?, cur?, param?, help?, divides? }

async function loadAlarms() {
    try {
        const res = await fetch('/api/alarms');
        if (!res.ok) return false;
        const j = await res.json();
        const m = new Map();
        for (const a of j.alarms || []) m.set(a.code, a);
        alarmTable = m;
        if (currentAlarms.length) updateAlarmBanner(currentAlarms);
        updateLimits();
        return m.size > 0;
    } catch (err) {
        console.error('[alarms] no se pudo cargar la tabla', err);
        return false;
    }
}

const hex2 = (code) => '0x' + code.toString(16).padStart(2, '0');

function alarmName(code) {
    const a = alarmTable.get(code);
    return a ? a.name : ('Alarma ' + hex2(code));
}

// Pérdida de comunicación: la genera el propio Nodo, no se puede confirmar y
// desaparece sola cuando vuelve la telemetría.
const ALM_LOCAL_COMMS = 0x15;

// ------------------------------------------------------------
//  Canvas: la resolución interna sigue al tamaño real en pantalla
//  (evita el desenfoque típico de <canvas> con CSS width/height). Se observa
//  el contenedor con ResizeObserver: el layout ocupa la pantalla y cambia
//  también al rotar el teléfono o abrir/cerrar la barra del navegador.
// ------------------------------------------------------------
function resizeCanvas() {
    const rect = canvas.getBoundingClientRect();
    const w = Math.max(1, Math.round(rect.width * window.devicePixelRatio));
    const h = Math.max(1, Math.round(rect.height * window.devicePixelRatio));
    if (canvas.width !== w || canvas.height !== h) {
        canvas.width = w;
        canvas.height = h;
    }
}

if (typeof ResizeObserver !== 'undefined') {
    new ResizeObserver(() => { resizeCanvas(); scheduleRedraw(); }).observe(canvas.parentElement);
} else {
    window.addEventListener('resize', () => { resizeCanvas(); scheduleRedraw(); });
}
resizeCanvas();

// ------------------------------------------------------------
//  Redibuja el ECG a partir del buffer actual.
// ------------------------------------------------------------
function drawEcg() {
    redrawScheduled = false;

    const w = canvas.width;
    const h = canvas.height;
    ctx.clearRect(0, 0, w, h);

    // Escala vertical: ECG filtrado 0.5-40 Hz del Holter (u16 con media escala de offset). Se auto-escala
    // al rango visible del buffer actual para que la traza siempre sea legible
    // sin calibración manual. Los null (cortes) no cuentan.
    let min = Infinity, max = -Infinity;
    for (const v of ecgBuffer) {
        if (v === null) continue;
        if (v < min) min = v;
        if (v > max) max = v;
    }
    drawPaperGrid(w, h);
    if (min === Infinity) return;          // nada que dibujar
    if (max === min) { max = min + 1; }
    const margin = h * 0.1;
    const usableH = h - margin * 2;

    ctx.strokeStyle = cssVar('--ecg', '#3ee87f');
    ctx.lineWidth = 1.5 * Math.max(1, window.devicePixelRatio);
    ctx.lineJoin = 'round';
    ctx.beginPath();

    const stepX = w / (MAX_POINTS - 1);
    let penDown = false;   // false al inicio y tras cada corte: el siguiente punto hace moveTo
    for (let i = 0; i < ecgBuffer.length; i++) {
        const v = ecgBuffer[i];
        if (v === null) { penDown = false; continue; }
        const x = i * stepX;
        const norm = (v - min) / (max - min); // 0..1
        const y = margin + usableH * (1 - norm);
        if (penDown) ctx.lineTo(x, y);
        else { ctx.moveTo(x, y); penDown = true; }
    }
    ctx.stroke();
}

// Papel milimetrado: 1 mm = 40 ms (25 mm/s), con línea gruesa cada 5 mm (200 ms) y cuadros iguales en vertical.
function drawPaperGrid(w, h) {
    const mm = w / (MAX_POINTS / 250 * 25);       // px por mm: la ventana son 5 s = 125 mm
    if (!(mm > 0.3)) return;   // canvas sin tamaño todavía
    ctx.lineWidth = 1;
    for (const [step, color] of [[1, cssVar('--c-paper1', 'rgba(62,232,127,0.06)')], [5, cssVar('--c-paper5', 'rgba(62,232,127,0.16)')]]) {
        if (step === 1 && mm < 3) continue;       // muy denso: solo la gruesa
        ctx.strokeStyle = color;
        ctx.beginPath();
        for (let x = 0; x <= w + 0.5; x += mm * step) { ctx.moveTo(Math.round(x) + 0.5, 0); ctx.lineTo(Math.round(x) + 0.5, h); }
        for (let y = h; y >= -0.5; y -= mm * step) { ctx.moveTo(0, Math.round(y) + 0.5); ctx.lineTo(w, Math.round(y) + 0.5); }
        ctx.stroke();
    }
}

function scheduleRedraw() {
    if (!redrawScheduled) {
        redrawScheduled = true;
        requestAnimationFrame(drawEcg);
    }
}

function clearEcg() {
    ecgBuffer = [];
    ecgBreakPending = true;
    scheduleRedraw();
}

// Agrega al buffer las muestras nuevas de un mensaje.
function appendEcg(samples, gap) {
    if (gap) ecgBreakPending = true;
    if (!Array.isArray(samples) || samples.length === 0) return;

    if (ecgBreakPending && ecgBuffer.length > 0 && ecgBuffer[ecgBuffer.length - 1] !== null) {
        ecgBuffer.push(null);
    }
    ecgBreakPending = false;

    ecgBuffer.push(...samples);
    if (ecgBuffer.length > MAX_POINTS) {
        ecgBuffer.splice(0, ecgBuffer.length - MAX_POINTS);
    }
    scheduleRedraw();
}

// Texto central del gráfico según el estado.
function updateChartMessage() {
    let text = '';
    if (!state.connected)           text = 'Sin conexión con el Holter.';
    else if (state.session === false) text = 'El ECG se graficará cuando se inicie el monitoreo.';
    chartMsg.textContent = text;
    chartMsg.classList.toggle('hidden', text === '');
}

// ------------------------------------------------------------
//  Indicadores de estado (electrodos, bomba, etc). `value` es el código del
//  Holter (0 = ok) o null si no hay dato: el indicador queda neutro.
// ------------------------------------------------------------
function setIcon(el, value) {
    const known = (typeof value === 'number');
    el.classList.toggle('ok',   known && value === 0);
    el.classList.toggle('fail', known && value !== 0);
    el.classList.toggle('na',   !known);
}

// Número entero para mostrar, o "--" si no es un número finito (null, NaN...).
function fmtInt(v) {
    return (typeof v === 'number' && Number.isFinite(v)) ? v.toFixed(0) : '--';
}

function updateAlarmBanner(alarms) {
    currentAlarms = alarms;
    if (alarms.length === 0) {
        alarmBanner.classList.add('hidden');
        return;
    }
    alarmBanner.classList.remove('hidden');
    // Prioridad: las fisiológicas (FC y presión; códigos < 0x10) van primero y en rojo; las técnicas en ámbar.
    const sorted = alarms.slice().sort((a, b) => (isPhysAlarm(b) - isPhysAlarm(a)) || (a - b));
    const phys = sorted.some(isPhysAlarm);
    alarmBanner.classList.toggle('alarm-phys', phys);
    alarmBanner.classList.toggle('alarm-tech', !phys);
    if (alarmTag) alarmTag.textContent = phys ? 'ALARMA' : 'AVISO TÉCNICO';
    alarmText.textContent = sorted.map(alarmLabel).join(' · ');
}

// Alarmas fisiológicas (taquicardia, bradicardia, PAS/PAD altas, hipotensión): códigos 0x01-0x0F.
function isPhysAlarm(code) { return code >= 0x01 && code < 0x10; }

// Límite de alarma conocido (el último que el Nodo envió al Holter, o el de fábrica).
function limitOf(code) {
    const a = alarmTable.get(code);
    if (!a || !a.editable) return null;
    return (typeof a.cur === 'number') ? a.cur : a.def;
}

function updateLimits() {
    const taq = limitOf(0x01), bra = limitOf(0x02), sbpHi = limitOf(0x03), dbpHi = limitOf(0x04), sbpLo = limitOf(0x05);
    if (hrLimits) hrLimits.textContent = (taq !== null || bra !== null) ? `▲ ${taq ?? '--'}\n▼ ${bra ?? '--'}` : '';
    if (bpLimits) bpLimits.textContent = (sbpHi !== null) ? `PAS ▲ ${sbpHi} ▼ ${sbpLo ?? '--'}\nPAD ▲ ${dbpHi ?? '--'}` : '';
}

function updateHrOut(hr) {
    if (!hrTile) return;
    const taq = limitOf(0x01), bra = limitOf(0x02);
    const out = typeof hr === 'number' && ((taq !== null && hr > taq) || (bra !== null && hr < bra));
    hrTile.classList.toggle('out', out);
}

// ------------------------------------------------------------
//  Barra superior: hora de este equipo y tiempo de monitoreo. El Holter guarda la hora
//  local como si fuera UTC (epoch "ingenuo"); la hora local del navegador se convierte igual.
// ------------------------------------------------------------
const naiveNow = () => Math.floor((Date.now() - new Date().getTimezoneOffset() * 60000) / 1000);
const p2 = (v) => String(v).padStart(2, '0');

function fmtElapsed(s) {
    s = Math.max(0, Math.floor(s));
    return `${p2(Math.floor(s / 3600))}:${p2(Math.floor(s / 60) % 60)}:${p2(s % 60)}`;
}

function updateHeader() {
    const now = new Date();
    if (hdrClock) hdrClock.textContent = `${p2(now.getHours())}:${p2(now.getMinutes())}:${p2(now.getSeconds())}`;
    if (!hdrSession) return;
    const d = lastData;
    if (!d || !state.connected) { hdrSession.textContent = 'Holter sin conexión'; return; }
    if (state.session !== true) { hdrSession.textContent = state.settling ? 'Preparando el monitoreo…' : 'Sin monitoreo en curso'; return; }
    const t0 = (typeof d.sd_session === 'number' && d.sd_session > 0) ? d.sd_session : null;
    if (t0 === null) { hdrSession.textContent = 'Monitoreo en curso'; return; }
    const st = new Date(t0 * 1000);
    hdrSession.innerHTML = `Monitoreo desde <b>${p2(st.getUTCHours())}:${p2(st.getUTCMinutes())}</b> del ` +
        `${p2(st.getUTCDate())}-${p2(st.getUTCMonth() + 1)} · <b>${fmtElapsed(naiveNow() - t0)}</b> de registro`;
}

// ------------------------------------------------------------
//  Alarmas confirmadas que siguen activas. fault (Slow_Telemetry[6]) refleja las alarmas
//  ACTIVAS del Holter con o sin ACK, y electrode != 0 es lead-off. Lo activo que ya no
//  está en el banner (porque se confirmó) se muestra aparte. Las alarmas de FC y presión
//  no tienen bit de falla: tras su ACK no hay forma de saber que siguen activas.
//  Espejo de FAULT_BIT_* en src/holter_protocol.h, salvo 0x10 (0x15: el Holter la da por
//  terminada al reconectar; la del dashboard es la del Nodo) y 0x80 (estado de falla del
//  Holter, sin alarma propia).
// ------------------------------------------------------------
const FAULT_ALARMS = [
    [0x01, 0x13],   // sobrepresión
    [0x02, 0x14],   // falla de actuador
    [0x04, 0x11],   // batería baja
    [0x08, 0x12],   // mala calidad de señal
    [0x20, 0x17],   // falla de SD
    [0x40, 0x16],   // manga presurizada
];
const ALM_LEAD_OFF = 0x10;

// Códigos activos según fault/electrode y que no están en el banner.
function confirmedStillActive(data, banner) {
    const out = [];
    if (typeof data.fault === 'number') {
        for (const [bit, code] of FAULT_ALARMS) {
            if ((data.fault & bit) !== 0 && !banner.includes(code)) out.push(code);
        }
    }
    if (typeof data.electrode === 'number' && data.electrode !== 0 && !banner.includes(ALM_LEAD_OFF)) {
        out.push(ALM_LEAD_OFF);
    }
    return out;
}

function updateConfirmedNote(codes) {
    if (codes.length === 0) {
        alarmConfirmed.classList.add('hidden');
        return;
    }
    alarmConfirmed.textContent = 'Confirmada, sigue activa: ' + codes.map(alarmLabel).join(' · ');
    alarmConfirmed.classList.remove('hidden');
}

// ------------------------------------------------------------
//  Presión: "midiendo…" y hora de la última lectura (la del navegador, en el flanco de
//  bajada de nibp_measuring: el Nodo no tiene reloj).
// ------------------------------------------------------------
let prevMeasuring = null;    // nibp_measuring del mensaje anterior (null = desconocido)
let lastNibp = null;         // { valid, time[, result, reason] } del último intento terminado en esta sesión
let lastNibpSeq = null;      // nibp_last.seq ya visto (el primero solo fija la línea base)

const hhmm = (d) => d.toLocaleTimeString('es-CL', { hour: '2-digit', minute: '2-digit' });

// Segundos hasta la próxima medición, en palabras.
function inTime(s) {
    if (s < 90) return `en ${Math.max(1, Math.round(s))} s`;
    return `en ~${Math.round(s / 60)} min`;
}

function updateNibpNote(data) {
    const measuring = (typeof data.nibp_measuring === 'boolean') ? data.nibp_measuring : null;
    const nl = (data.nibp_last && typeof data.nibp_last.seq === 'number') ? data.nibp_last : null;

    if (nl) {
        // Holter que informa cada intento (también los que no se pudieron hacer): manda su resultado.
        if (lastNibpSeq !== null && nl.seq !== lastNibpSeq && nl.result !== 0) {
            lastNibp = { valid: nl.result === 1, result: nl.result, reason: nl.reason, time: new Date() };
        }
        lastNibpSeq = nl.seq;
    } else if (prevMeasuring === true && measuring === false) {
        lastNibp = { valid: data.nibp_last_valid === true, time: new Date() };
    }
    prevMeasuring = measuring;
    if (state.session !== true) { lastNibp = null; lastNibpSeq = null; }   // sin monitoreo no hay lectura que recordar

    let text = '', warn = false;
    const next = (typeof data.nibp_next_s === 'number' && state.session === true) ? data.nibp_next_s : null;
    if (measuring === true) {
        text = 'Midiendo presión…';
    } else if (lastNibp) {
        const why = (lastNibp.result && window.HolterDB) ? window.HolterDB.nibpResultText(lastNibp.result, lastNibp.reason) : null;
        if (lastNibp.valid) {
            text = 'Última lectura válida: ' + hhmm(lastNibp.time);
        } else if (why) {
            text = `Medición de presión de las ${hhmm(lastNibp.time)}: ${why}. Los valores mostrados pueden no estar al día`;
            warn = true;
        } else {
            text = 'Última medición fallida (' + hhmm(lastNibp.time) + '): los valores mostrados pueden no estar al día';
            warn = true;
        }
        if (next !== null) text += ` · próxima ${inTime(next)}`;
    } else if (next !== null) {
        text = `${nl && nl.result !== 0 ? 'Próxima' : 'Primera'} medición de presión ${inTime(next)}`;
    }
    nibpNote.textContent = text;
    nibpNote.classList.toggle('hidden', text === '');
    nibpNote.classList.toggle('warn', warn);
}

// ------------------------------------------------------------
//  Sesión de monitoreo.
// ------------------------------------------------------------
const SESSION_MSG_OK_MS    = 6000;    // "iniciado · hora programada" se oculta solo
const SESSION_MSG_ERR_MS   = 10000;
const START_CONFIRM_MS     = 8000;    // plazo para que el Holter confirme sesión y hora

let sessionBusy = false;     // orden de inicio/parada en curso
let sessionMsgTimer = null;
let startFlow = null;        // { timer } mientras se espera la confirmación del Holter

// Mensaje junto al botón; hideMs = 0 lo deja hasta el siguiente.
function setSessionMsg(text, kind, hideMs) {
    clearTimeout(sessionMsgTimer);
    showStatus(sessionStatus, text, kind);
    if (hideMs > 0) {
        sessionMsgTimer = setTimeout(() => sessionStatus.classList.add('hidden'), hideMs);
    }
}

function updateSessionButtons() {
    const online = state.connected;
    // Iniciar espera a que termine la estabilización del ECG; Detener NO: el Holter lo acepta
    // en cuanto termina su secuencia de inicio y un Detener de emergencia no debe esperar.
    sessionStartBtn.disabled = !online || sessionBusy || state.settling || state.session === true;
    sessionStopBtn.disabled  = !online || sessionBusy || state.session === false;
}

function endStartFlow() {
    if (startFlow) clearTimeout(startFlow.timer);
    startFlow = null;
    sessionBusy = false;
    updateSessionButtons();
}

// Con la telemetría nueva: ¿el Holter ya confirmó sesión y hora?
function checkStartFlow(data) {
    if (!startFlow) return;
    // Solo un Holter con firmware anterior cancela el inicio por batería crítica (lo informa en "start"); el actual
    // inicia siempre, con la batería baja o sin poder leerla.
    if (data.start && startFlow.seq0 !== undefined && data.start.seq !== startFlow.seq0 && data.start.result === 2) {
        endStartFlow();
        const pct = typeof data.start.batt === 'number' ? ` (${data.start.batt} %)` : '';
        setSessionMsg(`No se inició: batería crítica${pct}. Cargue o cambie la batería e intente de nuevo.`,
                      'error', SESSION_MSG_ERR_MS);
        return;
    }
    if (data.session === true && data.time_prog === true) {
        endStartFlow();
        setSessionMsg('Monitoreo iniciado · hora programada correctamente', 'ok', SESSION_MSG_OK_MS);
    } else if (data.valid && data.session === null) {
        // Holter sin flags de estado: no se puede confirmar más que la orden aceptada.
        endStartFlow();
        setSessionMsg('Monitoreo iniciado', 'ok', SESSION_MSG_OK_MS);
    }
}

function startFlowTimeout() {
    const started = lastData && lastData.session === true;
    endStartFlow();
    if (started) {
        setSessionMsg('Monitoreo iniciado, pero no se pudo programar la hora del Holter.', 'warn', SESSION_MSG_ERR_MS);
    } else {
        setSessionMsg('El Holter no confirmó el inicio del monitoreo.', 'error', SESSION_MSG_ERR_MS);
    }
}

async function startMonitoring() {
    if (sessionBusy) return;
    sessionBusy = true;
    updateSessionButtons();
    setSessionMsg('Enviando orden de inicio…', 'info', 0);
    // Contador de inicios del Holter antes de esta orden: un resultado con otro contador es el de esta orden.
    const seq0 = (lastData && lastData.start) ? lastData.start.seq : null;

    beginPending(CMD_SESSION, 1, (failure) => {
        if (failure !== null) {
            endStartFlow();
            setSessionMsg(failText(failure, 'El Holter rechazó el inicio (puede estar ocupado)'),
                          'error', SESSION_MSG_ERR_MS);
            return;
        }
        // Orden aceptada: falta la confirmación por telemetría (sesión + hora).
        setSessionMsg('Orden enviada; esperando la confirmación del Holter…', 'info', 0);
        startFlow = { timer: setTimeout(startFlowTimeout, START_CONFIRM_MS), seq0 };
        if (lastData) checkStartFlow(lastData);
    });

    // El Nodo reenvía la hora local del navegador; el Holter la programa en su RTC.
    const d = new Date();
    try {
        const res = await postJson('/api/session', {
            action: 'start',
            y: d.getFullYear(), mo: d.getMonth() + 1, d: d.getDate(),
            h: d.getHours(), mi: d.getMinutes(), s: d.getSeconds(),
        });
        if (!res.ok) {
            cancelPending();
            endStartFlow();
            setSessionMsg(await errorText(res, 'No se pudo enviar la orden de inicio'), 'error', SESSION_MSG_ERR_MS);
        }
        // Si fue aceptada, el resultado llega por el WebSocket.
    } catch (err) {
        console.error('[session] falló', err);
        cancelPending();
        endStartFlow();
        setSessionMsg('Error de red al iniciar el monitoreo', 'error', SESSION_MSG_ERR_MS);
    }
}

// ¿El Nodo exige el PIN para detener? (REQUIRE_PIN_FOR_STOP en src/config.h; GET /api/config)
let pinForStop = false;

async function loadConfig() {
    try {
        const res = await fetch('/api/config');
        if (res.ok) pinForStop = (await res.json()).pin_for_stop === true;
    } catch (err) {
        console.error('[config] no se pudo cargar', err);
    }
}

const stopPinRow   = $('stop-pin-row');
const stopPinInput = $('stop-pin');
const stopError    = $('stop-error');

function openStopDialog(errorMsg) {
    // Al detener se apaga la SD: lo que todavía no se copió a este equipo queda solo en la tarjeta.
    const st = holterSync ? holterSync.status() : null;
    const warn = st && st.holter && st.missing > 60;
    stopHistWarn.textContent = warn
        ? `Aún faltan ~${Math.max(1, st.behindMin)} min del registro por copiar a este equipo. Si detiene ahora, esa parte quedará solo en la tarjeta SD.`
        : '';
    stopHistWarn.classList.toggle('hidden', !warn);
    stopPinInput.value = '';
    stopPinRow.classList.toggle('hidden', !pinForStop);
    stopError.textContent = errorMsg || '';
    stopError.classList.toggle('hidden', !errorMsg);
    stopDialog.showModal();
    if (pinForStop) stopPinInput.focus();
}

async function stopMonitoring(pin) {
    if (sessionBusy) return;
    sessionBusy = true;
    updateSessionButtons();
    setSessionMsg('Enviando orden de detención…', 'info', 0);

    const finish = () => { sessionBusy = false; updateSessionButtons(); };

    beginPending(CMD_SESSION, 1, (failure) => {
        finish();
        if (failure === null) setSessionMsg('Monitoreo detenido', 'ok', SESSION_MSG_OK_MS);
        else setSessionMsg(failText(failure, 'El Holter rechazó la orden (puede estar ocupado)'),
                           'error', SESSION_MSG_ERR_MS);
    });

    try {
        const body = { action: 'stop' };
        if (pinForStop) body.pin = pin;
        const res = await postJson('/api/session', body);
        if (res.status === 403 || res.status === 429) {
            // PIN incorrecto o bloqueado: se vuelve a pedir en el mismo diálogo.
            cancelPending();
            finish();
            sessionStatus.classList.add('hidden');
            openStopDialog(await errorText(res, 'PIN incorrecto'));
        } else if (!res.ok) {
            cancelPending();
            finish();
            setSessionMsg(await errorText(res, 'No se pudo enviar la orden de detención'), 'error', SESSION_MSG_ERR_MS);
        }
    } catch (err) {
        console.error('[session] falló', err);
        cancelPending();
        finish();
        setSessionMsg('Error de red al detener el monitoreo', 'error', SESSION_MSG_ERR_MS);
    }
}

sessionStartBtn.addEventListener('click', startMonitoring);
sessionStopBtn.addEventListener('click', () => openStopDialog(''));
$('stop-cancel-btn').addEventListener('click', () => stopDialog.close());
$('stop-confirm-btn').addEventListener('click', () => {
    const pin = stopPinInput.value;
    if (pinForStop && pin === '') {
        stopError.textContent = 'Ingrese el PIN para detener el monitoreo';
        stopError.classList.remove('hidden');
        stopPinInput.focus();
        return;
    }
    stopPinInput.value = '';
    stopDialog.close();
    stopMonitoring(pin);
});
stopPinInput.addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter') { ev.preventDefault(); $('stop-confirm-btn').click(); }
});

// ------------------------------------------------------------
//  Indicador de conexión con la calidad del enlace BLE (RSSI que mide el Nodo), para probar el
//  alcance en terreno: buena >= -70 dBm, regular hasta -85 dBm, débil por debajo (cortes probables).
// ------------------------------------------------------------
function rssiLabel(rssi) {
    if (typeof rssi !== 'number') return null;
    return rssi >= -70 ? 'señal buena' : (rssi >= -85 ? 'señal regular' : 'señal débil');
}
function updateConnBadge(d) {
    const on = !!(d && d.connected);
    const lbl = on ? rssiLabel(d.rssi) : null;
    connBadge.textContent = on ? (lbl ? `Conectado · ${lbl}` : 'Conectado') : 'Sin conexión';
    connBadge.classList.toggle('badge-on', on && lbl !== 'señal débil');
    connBadge.classList.toggle('badge-warn', on && lbl === 'señal débil');
    connBadge.classList.toggle('badge-off', !on);
    const drops = (d && typeof d.link_drops === 'number') ? d.link_drops : null;
    connBadge.title = on && typeof d.rssi === 'number'
        ? `RSSI ${d.rssi} dBm` + (drops !== null ? ` · ${drops} corte(s) del enlace desde que arrancó el Nodo` : '')
        : (drops ? `${drops} corte(s) del enlace desde que arrancó el Nodo` : '');
}

// ------------------------------------------------------------
//  Aplica un mensaje de telemetría recibido por WebSocket.
// ------------------------------------------------------------
function applyTelemetry(data) {
    lastData = data;
    const prevSession = state.session;

    state = {
        connected: !!data.connected,
        session: (typeof data.session === 'boolean') ? data.session : null,
        settling: data.settling === true,
    };

    updateConnBadge(data);

    // null = sin dato (sin Holter, reposo, telemetría vencida o FC sin medición vigente).
    vHr.textContent   = fmtInt(data.hr);
    vSbp.textContent  = fmtInt(data.sbp);
    vDbp.textContent  = fmtInt(data.dbp);
    vMap.textContent  = fmtInt(data.map);
    vBatt.textContent = fmtInt(data.battery);
    if (battBar) {
        const b = (typeof data.battery === 'number') ? Math.max(0, Math.min(100, data.battery)) : 0;
        battBar.style.width = b + '%';
        const lowThr = limitOf(0x11) ?? 15;
        battBar.classList.toggle('low', typeof data.battery === 'number' && data.battery <= lowThr);
    }
    updateHrOut(data.hr);

    setIcon(icElectrode, data.electrode);
    updateElectrodeIcon(data.electrode);
    setIcon(icPump,      data.pump);
    setIcon(icValve,     data.valve);
    setIcon(icFault,     data.fault);
    // SD: sin dato (null) o sin sesión queda neutra; grabando = ok; error = falla.
    setIcon(icSd, data.sd_err === true ? 1 : (data.sd === true ? 0 : null));

    // Un inicio o una parada no continúan la señal anterior; sin enlace tampoco.
    if (prevSession !== null && state.session !== null && prevSession !== state.session) clearEcg();
    if (!state.connected) {
        if (ecgBuffer.length) clearEcg();
        ecgBreakPending = true;
    } else if (state.session !== false) {
        appendEcg(data.ecg, data.ecg_gap);
    }

    updateChartMessage();
    const banner = Array.isArray(data.alarms) ? data.alarms : [];
    updateAlarmBanner(banner);
    updateConfirmedNote(confirmedStillActive(data, banner));
    updateNibpNote(data);
    interruptedNote.classList.toggle('hidden', !(data.interrupted === true && state.session !== true));
    if (interruptedCause) {
        const r = data.reset;
        const why = (r && window.HolterDB) ? window.HolterDB.resetCauseText(r.kind, r.detail) : '';
        interruptedCause.textContent = why ? `Causa: ${why}.` : '';
    }
    updateSessionButtons();
    checkStartFlow(data);
    handleCmdResults(data);
    checkSdErase(data);
    updateHeader();
    if (holterSync) holterSync.onTelemetry(data);
}

// ------------------------------------------------------------
//  WebSocket con reconexión automática (el AP puede perder
//  clientes brevemente; no se debe requerir recargar la página).
// ------------------------------------------------------------
// Vigilancia de la telemetría: con el socket abierto, el Nodo manda un JSON cada 200 ms. Si pasan
// WS_STALE_MS sin ninguno (Nodo trabado, socket medio muerto tras suspender el equipo, etc.) la página no
// debe seguir mostrando el último estado como si fuera actual: se descarta el socket y se reconecta.
// Los "P,..." del modo prueba no cuentan (los responde otra parte del Nodo).
const WS_STALE_MS = 4000;
let wsCur = null;
let lastJsonAt = 0;

function connectWebSocket() {
    const ws = new WebSocket(`ws://${location.host}/ws`);
    wsCur = ws;
    lastJsonAt = performance.now();
    ws.binaryType = 'arraybuffer';   // las tramas del histórico llegan como mensajes binarios
    if (window.__holterTest) window.__holterTest.attach(ws);   // modo prueba (?test=1, test_mode.js)

    ws.onopen = () => {
        console.log('[WS] conectado');
        // Si el Nodo se reinició, su contador de comandos vuelve a empezar:
        // la línea base se toma de nuevo con el primer mensaje.
        lastCmdSeq = null;
        if (alarmTable.size === 0) loadAlarms();
    };

    ws.onmessage = (evt) => {
        const tRecv = performance.now();   // modo prueba: hora de llegada, antes de cualquier proceso
        if (typeof evt.data !== 'string') {
            if (holterSync) holterSync.onBinary(evt.data);
            return;
        }
        // Respuesta "P,..." a un ping del modo prueba (el JSON siempre empieza con '{').
        if (evt.data.charCodeAt(0) === 80) {
            if (window.__holterTest) window.__holterTest.onPong(tRecv, evt.data);
            return;
        }
        let data;
        lastJsonAt = performance.now();
        try {
            data = JSON.parse(evt.data);
        } catch (err) {
            console.error('[WS] JSON inválido', err);
            return;
        }
        if (window.__holterTest) window.__holterTest.onTelemetry(tRecv, data);
        try {
            applyTelemetry(data);
        } catch (err) {
            console.error('[WS] error al aplicar el mensaje', err);
        }
    };

    ws.onclose = () => {
        console.log('[WS] desconectado, reintentando en 2 s');
        wsClosedReset();
        setTimeout(connectWebSocket, 2000);
    };

    ws.onerror = () => {
        ws.close();
    };
}

// Lo que se hace al perder el socket: nada de lo mostrado sigue vigente.
function wsClosedReset() {
    state = { connected: false, session: null, settling: false };
    prevMeasuring = null;
    lastNibp = null;
    lastNibpSeq = null;
    nibpNote.classList.add('hidden');
    updateElectrodeIcon(null);   // sin telemetría no se nombra ningún electrodo
    updateConnBadge(null);
    clearEcg();
    updateChartMessage();
    updateSessionButtons();
    updateHeader();
}

setInterval(() => {
    const ws = wsCur;
    if (!ws || ws.readyState !== 1 || performance.now() - lastJsonAt < WS_STALE_MS) return;
    console.warn(`[WS] ${WS_STALE_MS / 1000} s sin telemetría del Nodo: se reconecta`);
    // Sin esperar el cierre ordenado (con el socket trabado puede tardar mucho): se suelta y se abre otro.
    ws.onclose = null;
    ws.onmessage = null;
    ws.onerror = null;
    try { ws.close(); } catch (_) { /* ya cerrado */ }
    wsCur = null;
    wsClosedReset();
    connBadge.textContent = 'Sin datos del Nodo';
    setTimeout(connectWebSocket, 500);
}, 1000);

// ------------------------------------------------------------
//  Confirmar (ACK) las alarmas activas mostradas. La alarma local de pérdida
//  de comunicación no se envía al Holter (no la conoce).
// ------------------------------------------------------------
alarmAckBtn.addEventListener('click', async () => {
    const codes = currentAlarms.filter((c) => c !== ALM_LOCAL_COMMS);
    if (codes.length === 0) {
        showStatus(ackStatus, 'La pérdida de comunicación se retira sola al volver el enlace', 'ok');
        return;
    }

    ackStatus.classList.add('hidden');
    showStatus(ackStatus, 'Enviando…', 'info');
    beginPending(CMD_ACK, codes.length, (failure) => {
        if (failure === null) showStatus(ackStatus, 'Alarma confirmada', 'ok');
        else showStatus(ackStatus, failText(failure, 'No se pudo confirmar la alarma'), 'error');
    });

    for (const code of codes) {
        try {
            const res = await postJson('/api/ack', { code });
            if (!res.ok) {
                cancelPending();
                showStatus(ackStatus, await errorText(res, 'No se pudo confirmar la alarma'), 'error');
                return;
            }
        } catch (err) {
            console.error('[ACK] falló', err);
            cancelPending();
            showStatus(ackStatus, 'Error de red al confirmar la alarma', 'error');
            return;
        }
    }
    // Si fueron aceptados, los resultados finales llegan por el WebSocket.
});

// ------------------------------------------------------------
//  Modo Técnico: el PIN se valida en el ESP32, no aquí. Hasta que el Nodo lo
//  acepta (200) no se muestra nada de los umbrales; al cerrar el diálogo
//  vuelve a bloquearse. La misma lista trae los umbrales de alarma y los
//  parámetros de la sección de presión (polaridad de la válvula, umbrales del
//  método oscilométrico, recta mV/mmHg del sensor e intervalo de medición).
// ------------------------------------------------------------
let selectedAlarm = null;   // entrada de alarmTable con umbral

function resetTechDialog() {
    techPin = null;
    if (typeof sdEraseDisarm === 'function' && sdEraseBtn) {
        sdEraseDisarm();
        if (!sdEraseFlow) sdEraseStatus.classList.add('hidden');
    }
    selectedAlarm = null;
    techPinForm.classList.remove('hidden');
    techPanel.classList.add('hidden');
    techPinInput.value = '';
    techError.classList.add('hidden');
    closeAlarmList(false);
    alarmBtn.textContent = 'Seleccionar alarma o parámetro';
    thrValueInput.value = '';
    thrValueInput.disabled = true;
    thrValueInput.classList.remove('invalid');
    thrHint.textContent = 'Seleccione una alarma o un parámetro';
    thrError.classList.add('hidden');
    thrSubmitBtn.disabled = true;
    thrStatus.classList.add('hidden');
}

techOpenBtn.addEventListener('click', () => {
    resetTechDialog();
    techDialog.showModal();
    techPinInput.focus();
});
techCloseBtn.addEventListener('click', () => techDialog.close());
techDialog.addEventListener('close', () => { cancelPendingOf(CMD_THRESHOLD); resetTechDialog(); });

function cancelPendingOf(type) {
    if (pending && pending.type === type) cancelPending();
}

function lockTechPanel(message) {
    resetTechDialog();
    techError.textContent = message;
    techError.classList.remove('hidden');
    techPinInput.focus();
}

techPinForm.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    techError.classList.add('hidden');
    const pin = techPinInput.value;
    try {
        const res = await postJson('/api/pin', { pin });
        if (res.ok) {
            techPin = pin;
            techPinInput.value = '';
            await loadAlarms();   // siempre: "cur" (último umbral enviado) puede haber cambiado desde otro navegador
            buildAlarmList();
            techPinForm.classList.add('hidden');
            techPanel.classList.remove('hidden');
            alarmBtn.focus();
        } else {
            lockTechPanel(await errorText(res, 'PIN incorrecto'));
        }
    } catch (err) {
        console.error('[pin] falló', err);
        lockTechPanel('Error de red al validar el PIN');
    }
});

// ---------- Lista de alarmas (listbox accesible) ----------
let activeIdx = -1;

function editableAlarms() {
    return [...alarmTable.values()].filter((a) => a.editable);
}

function buildAlarmList() {
    alarmList.textContent = '';
    for (const a of editableAlarms()) {
        const li = document.createElement('li');
        li.id = 'alarm-opt-' + a.code;
        li.setAttribute('role', 'option');
        li.setAttribute('aria-selected', 'false');
        li.dataset.code = String(a.code);

        const title = document.createElement('span');
        title.textContent = a.name;
        const code = document.createElement('span');
        code.className = 'code';
        code.textContent = hex2(a.code);
        li.append(title, code);

        li.addEventListener('click', () => { selectAlarm(a.code); closeAlarmList(true); });
        li.addEventListener('mousemove', () => { setActive(optionIndex(li)); });
        alarmList.appendChild(li);
    }
    if (alarmList.children.length === 0) {
        thrHint.textContent = 'No se pudo cargar la lista de alarmas y parámetros';
    }
}

const optionEls = () => [...alarmList.children];
const optionIndex = (li) => optionEls().indexOf(li);

function setActive(i) {
    const opts = optionEls();
    if (opts.length === 0) return;
    activeIdx = Math.max(0, Math.min(opts.length - 1, i));
    opts.forEach((o, k) => o.classList.toggle('active', k === activeIdx));
    alarmList.setAttribute('aria-activedescendant', opts[activeIdx].id);
    opts[activeIdx].scrollIntoView({ block: 'nearest' });
}

function openAlarmList() {
    if (alarmList.children.length === 0) buildAlarmList();
    alarmList.classList.remove('hidden');
    alarmBtn.setAttribute('aria-expanded', 'true');
    const sel = selectedAlarm ? optionEls().findIndex((o) => o.dataset.code === String(selectedAlarm.code)) : 0;
    setActive(sel < 0 ? 0 : sel);
    alarmList.focus();
}

function closeAlarmList(focusBtn) {
    alarmList.classList.add('hidden');
    alarmBtn.setAttribute('aria-expanded', 'false');
    if (focusBtn) alarmBtn.focus();
}

alarmBtn.addEventListener('click', () => {
    if (alarmList.classList.contains('hidden')) openAlarmList();
    else closeAlarmList(true);
});

alarmBtn.addEventListener('keydown', (ev) => {
    if (ev.key === 'ArrowDown' || ev.key === 'ArrowUp') { ev.preventDefault(); openAlarmList(); }
});

alarmList.addEventListener('keydown', (ev) => {
    switch (ev.key) {
        case 'ArrowDown': ev.preventDefault(); setActive(activeIdx + 1); break;
        case 'ArrowUp':   ev.preventDefault(); setActive(activeIdx - 1); break;
        case 'Home':      ev.preventDefault(); setActive(0); break;
        case 'End':       ev.preventDefault(); setActive(optionEls().length - 1); break;
        case 'Enter':
        case ' ': {
            ev.preventDefault();
            const o = optionEls()[activeIdx];
            if (o) selectAlarm(Number(o.dataset.code));
            closeAlarmList(true);
            break;
        }
        case 'Escape':
            ev.preventDefault();
            ev.stopPropagation();   // no cierra el diálogo, solo la lista
            closeAlarmList(true);
            break;
        case 'Tab':
            closeAlarmList(false);
            break;
        default: break;
    }
});

// Un clic fuera de la lista la cierra.
document.addEventListener('click', (ev) => {
    if (alarmList.classList.contains('hidden')) return;
    if (ev.target === alarmBtn || alarmList.contains(ev.target)) return;
    closeAlarmList(false);
});

// ---------- Selección y validación del umbral ----------
function selectAlarm(code) {
    const a = alarmTable.get(code);
    if (!a || !a.editable) return;
    selectedAlarm = a;
    alarmBtn.textContent = `${a.name} · ${hex2(a.code)}`;
    optionEls().forEach((o) => o.setAttribute('aria-selected', String(o.dataset.code === String(code))));

    thrValueInput.disabled = false;
    thrValueInput.value = '';
    // cur = último valor que el Nodo le envió al Holter (o el default si nunca envió uno). El Holter
    // no permite leer el suyo, así que puede estar desactualizado: se rotula "último enviado".
    const cur = (typeof a.cur === 'number') ? a.cur : a.def;
    thrValueInput.placeholder = String(cur);
    thrHint.textContent = thrHintText(a, cur);
    thrStatus.classList.add('hidden');
    validateThreshold();
    thrValueInput.focus();
}

// Texto de ayuda bajo el valor: rango, último valor enviado y, en los parámetros de presión, qué significa.
function thrHintText(a, cur) {
    const unit = a.unit ? ` ${a.unit}` : '';
    return `Rango: ${a.min}–${a.max}${unit} · solo enteros · último enviado: ${cur}` + (a.help ? ` · ${a.help}` : '');
}

// Devuelve { ok, value, msg } para el texto escrito. Sin texto: ni ok ni mensaje.
function checkThresholdText(text) {
    const t = text.trim();
    if (t === '' || !selectedAlarm) return { ok: false, msg: '' };
    if (/^\d+$/.test(t)) {
        const value = parseInt(t, 10);
        const { min, max, unit } = selectedAlarm;
        if (value < min || value > max) {
            return { ok: false, msg: `Fuera de rango (${min} a ${max} ${unit})` };
        }
        const div = selectedAlarm.divides;
        if (typeof div === 'number' && div > 0 && (value <= 0 || div % value !== 0)) {
            return { ok: false, msg: `Debe dividir a ${div} (5, 6, 10, 12, 15, 20, 30 o 60)` };
        }
        return { ok: true, value, msg: '' };
    }
    if (/^[+-]?\d*[.,]\d+$/.test(t) || /^[+-]?\d+[.,]$/.test(t)) {
        return { ok: false, msg: 'No acepta decimales' };
    }
    return { ok: false, msg: 'Ingrese un número entero' };
}

function validateThreshold() {
    const r = checkThresholdText(thrValueInput.value);
    thrValueInput.classList.toggle('invalid', r.msg !== '');
    thrSubmitBtn.disabled = !r.ok;
    if (r.msg) {
        thrError.textContent = r.msg;
        thrError.classList.remove('hidden');
    } else {
        thrError.classList.add('hidden');
    }
    return r;
}

thrValueInput.addEventListener('input', () => {
    thrStatus.classList.add('hidden');
    validateThreshold();
});
thrValueInput.addEventListener('keydown', (ev) => {
    if (ev.key === 'Enter' && !thrSubmitBtn.disabled) { ev.preventDefault(); thrSubmitBtn.click(); }
});

thrSubmitBtn.addEventListener('click', async () => {
    const r = validateThreshold();
    if (!r.ok || !selectedAlarm || techPin === null) return;

    const a = selectedAlarm;
    const value = r.value;
    thrStatus.classList.add('hidden');
    showStatus(thrStatus, 'Enviando…', 'info');
    thrSubmitBtn.disabled = true;

    beginPending(CMD_THRESHOLD, 1, (failure) => {
        thrSubmitBtn.disabled = !validateThreshold().ok;
        if (failure === null) {
            a.cur = value;   // el Nodo ya lo recordó (NVS): se refleja en la pantalla sin recargar la tabla
            updateLimits();
            if (selectedAlarm === a) {
                thrValueInput.placeholder = String(value);
                thrHint.textContent = thrHintText(a, value);
            }
            showStatus(thrStatus, a.param
                ? `Parámetro guardado: ${a.name} = ${value}${a.unit ? ' ' + a.unit : ''} · vale desde la próxima medición de presión`
                : `Umbral guardado: ${a.name} = ${value} ${a.unit}`, 'ok');
        }
        else showStatus(thrStatus, failText(failure, 'El Holter rechazó el valor'), 'error');
    });

    try {
        const res = await postJson('/api/threshold', { pin: techPin, alarm_code: a.code, value });

        if (res.status === 403 || res.status === 429) {
            cancelPending();
            lockTechPanel(await errorText(res, 'PIN incorrecto'));
        } else if (!res.ok) {
            cancelPending();
            thrSubmitBtn.disabled = !validateThreshold().ok;
            showStatus(thrStatus, await errorText(res, 'No se pudo guardar el valor'), 'error');
        }
        // Si fue aceptado, el resultado final llega por el WebSocket.
    } catch (err) {
        console.error('[threshold] falló', err);
        cancelPending();
        thrSubmitBtn.disabled = !validateThreshold().ok;
        showStatus(thrStatus, 'Error de red al guardar el valor', 'error');
    }
});

// ------------------------------------------------------------
//  Borrar la microSD del Holter (Modo Técnico, con el PIN ya validado). Solo con el monitoreo
//  detenido. Dos clics: el primero arma el botón 5 s. El Holter responde al aceptar (cmds) y
//  después informa el avance y el resultado en "sd_erase" (running -> ok | fail).
// ------------------------------------------------------------
const SD_ERASE_TIMEOUT_MS = 75000;   // el Holter se da 60 s (SD_ERASE_TIMEOUT_MS del MCU)
const sdEraseBtn    = $('sd-erase-btn');
const sdEraseStatus = $('sd-erase-status');
const SD_ERASE_LABEL = 'Borrar registros de la microSD';
let sdEraseArmed = null;   // temporizador del primer clic
let sdEraseFlow = null;    // { sawRunning, timer } mientras se espera el resultado

function sdEraseDisarm() {
    clearTimeout(sdEraseArmed);
    sdEraseArmed = null;
    if (sdEraseBtn) sdEraseBtn.textContent = SD_ERASE_LABEL;
}

function updateSdEraseButton() {
    if (!sdEraseBtn) return;
    const idle = state.connected && state.session === false && !state.settling;
    sdEraseBtn.disabled = !idle || sdEraseFlow !== null;
    sdEraseBtn.title = state.session === true ? 'Detenga el monitoreo para borrar la tarjeta' : '';
    if (!idle && sdEraseArmed) sdEraseDisarm();
}

function finishSdErase(text, kind) {
    if (!sdEraseFlow) return;
    clearTimeout(sdEraseFlow.timer);
    sdEraseFlow = null;
    if (text) showStatus(sdEraseStatus, text, kind || 'error');
    updateSdEraseButton();
}

// Con cada telemetría: avance y resultado del borrado pedido desde este navegador.
function checkSdErase(data) {
    updateSdEraseButton();
    if (!sdEraseFlow || !data.sd_erase) return;
    const st = data.sd_erase.state, n = data.sd_erase.files;
    if (st === 'running') {
        if (!sdEraseFlow.sawRunning) showStatus(sdEraseStatus, 'Borrando la tarjeta…', 'info');
        sdEraseFlow.sawRunning = true;
        return;
    }
    if (!sdEraseFlow.sawRunning) return;   // todavía el resultado de un borrado anterior
    if (st === 'ok') {
        finishSdErase(n === 0 ? 'La tarjeta ya no tenía registros' : `Tarjeta libre: ${n} registro${n === 1 ? '' : 's'} borrado${n === 1 ? '' : 's'}`, 'ok');
    } else {
        finishSdErase(`El borrado falló${n ? ` después de borrar ${n}` : ''}: la tarjeta no respondió o no se pudo borrar un archivo`, 'error');
    }
}

if (sdEraseBtn) {
    sdEraseBtn.addEventListener('click', async () => {
        if (!sdEraseArmed) {
            sdEraseArmed = setTimeout(sdEraseDisarm, 5000);
            sdEraseBtn.textContent = '¿Seguro? Clic de nuevo para borrar';
            showStatus(sdEraseStatus, 'Se borrarán todos los registros de la tarjeta del Holter.', 'warn');
            return;
        }
        sdEraseDisarm();
        if (techPin === null || sdEraseFlow) return;
        showStatus(sdEraseStatus, 'Enviando…', 'info');
        sdEraseFlow = { sawRunning: false, timer: setTimeout(() => finishSdErase('El Holter no informó el resultado del borrado'), SD_ERASE_TIMEOUT_MS) };
        updateSdEraseButton();
        beginPending(CMD_SESSION, 1, (failure) => {
            if (failure !== null) finishSdErase(failText(failure, 'El Holter rechazó el borrado (¿monitoreo en curso?)'));
            else if (sdEraseFlow && !sdEraseFlow.sawRunning) showStatus(sdEraseStatus, 'Borrando la tarjeta…', 'info');
        });
        try {
            const res = await postJson('/api/sd_erase', { pin: techPin });
            if (res.status === 403 || res.status === 429) {
                cancelPending();
                finishSdErase(null);
                lockTechPanel(await errorText(res, 'PIN incorrecto'));
            } else if (!res.ok) {
                cancelPending();
                finishSdErase(await errorText(res, 'No se pudo pedir el borrado'));
            }
        } catch (err) {
            console.error('[sd_erase] falló', err);
            cancelPending();
            finishSdErase('Error de red al pedir el borrado');
        }
    });
}

// ------------------------------------------------------------
//  Histórico local (holter_db.js). Sin IndexedDB (navegador antiguo o modo que la
//  bloquea) el dashboard en vivo funciona igual y se avisa en el panel.
// ------------------------------------------------------------
let holterSync = null;

function fmtRate(bps) {
    return bps >= 1024 ? `${(bps / 1024).toFixed(1)} KB/s` : `${bps} B/s`;
}

function updateHistStatus(st) {
    if (!histStatus) return;
    if (!st.ready) {
        histStatus.textContent = st.error ? 'Registro no disponible en este navegador (sin almacenamiento local)' : '';
        return;
    }
    if (st.error) {
        // La copia se detuvo al guardar (p. ej. el almacenamiento del navegador se llenó): se dice en vez de quedar
        // "copiando" para siempre. La tarjeta SD del Holter conserva todo.
        histStatus.textContent = st.quotaFull
            ? 'Registro: el almacenamiento de este navegador está lleno. Borre sesiones antiguas del registro (la SD del Holter conserva todo).'
            : `Registro: no se pudo guardar en este equipo (${st.error}); se reintenta solo`;
        window.dispatchEvent(new Event('holter-sync-status'));
        return;
    }
    if (!st.holter) {
        histStatus.textContent = 'Registro: sin monitoreo en curso';
        return;
    }
    // La presión y los eventos se copian primero (copia prioritaria), el ECG después.
    const prs = st.prioTotal === null ? '' : (st.prioMissing === 0 ? 'presión al día · ' : `presión ${st.prioHave}/${st.prioTotal} · `);
    if (st.missing === 0) {
        histStatus.textContent = 'Registro: al día en este equipo';
    } else {
        const eta = st.etaMin !== null ? ` · ~${st.etaMin} min para ponerse al día` : '';
        const rate = st.rateBps > 0 ? ` · ${fmtRate(st.rateBps)}` : '';
        histStatus.textContent = `Registro: ${prs}ECG ${st.pct ?? 0} % en este equipo (faltan ~${Math.max(1, st.behindMin)} min)${rate}${eta}`;
    }
    window.dispatchEvent(new Event('holter-sync-status'));
}

function initHistory() {
    const HDB = window.HolterDB;
    if (!HDB || typeof indexedDB === 'undefined') {
        updateHistStatus({ ready: false, error: 'sin IndexedDB' });
        return;
    }
    // Pide almacenamiento persistente (que el navegador no borre el registro por falta de espacio). Solo existe en
    // contextos seguros (https o localhost): servido por http desde el Nodo normalmente no está, y no pasa nada.
    try {
        if (navigator.storage && typeof navigator.storage.persist === 'function') navigator.storage.persist().catch(() => {});
    } catch (e) { /* sin API de almacenamiento */ }
    new HDB.Store().open()
        .then((store) => new HDB.SyncEngine({ store, post: postJson, onChange: updateHistStatus }).init())
        .then((eng) => {
            holterSync = eng;
            window.holterSync = eng;
            window.dispatchEvent(new Event('holter-sync-ready'));
        })
        .catch((err) => {
            console.error('[histórico] no disponible', err);
            updateHistStatus({ ready: false, error: String(err) });
        });
}

// Nombre legible de una alarma (lo usa también el registro de la sesión).
window.holterAlarmName = (code) => alarmName(code);

// ------------------------------------------------------------
//  Arranque
// ------------------------------------------------------------
initHistory();
updateHeader();
setInterval(updateHeader, 1000);
updateChartMessage();
updateSessionButtons();
loadAlarms();
loadConfig();

// Modo prueba (validación cuantitativa, PROTOCOLO_VALIDACION.md): SOLO con ?test=1 en la URL se carga
// test_mode.js ANTES de abrir el WebSocket (así se engancha al socket desde el primer mensaje). Sin ?test=1
// no se carga nada y el dashboard es el de siempre.
function startWebSocket() {
    let test = false;
    try { test = new URLSearchParams(location.search).get('test') === '1'; } catch (_) { test = false; }
    if (!test) {
        connectWebSocket();
        return;
    }
    const sc = document.createElement('script');
    sc.src = 'test_mode.js';
    sc.onload = sc.onerror = () => connectWebSocket();
    document.head.appendChild(sc);
}
startWebSocket();
