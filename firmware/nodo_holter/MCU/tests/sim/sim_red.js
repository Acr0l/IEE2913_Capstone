// sim_red.js - Simula el camino Holter -> BLE -> Nodo -> WebSocket -> navegador para los paquetes de sim_sesion.c, y
// escribe lo que la prueba real deja en el PC:
//   nodo.log  como lo graba MCU/python/log_serial.py (hora del PC <TAB> linea del serial del Nodo), con las lineas que
//             imprime el firmware del Nodo (test_ble.cpp: "#TEST,on", "R,<t_us>,<seq>"; web_server.cpp: "#SES,...")
//   nav.csv   generado por el test_mode.js REAL del dashboard (Nodo/data/test_mode.js), alimentado con los mismos
//             mensajes que le llegarian: respuestas "P,<id>,<t_us>" a sus pings y JSON con "ecg_seqs"
//   verdad_red.json  lo inyectado (paquetes perdidos, latencias de cada tramo)
// Uso: node sim_red.js <paquetes.csv> <Nodo/data/test_mode.js>
'use strict';
const fs = require('fs');
const path = require('path');

const [pkCsv, testModeJs] = process.argv.slice(2);
let seed = 12345;
const rnd = () => { seed = (seed * 1103515245 + 12345) & 0x7fffffff; return seed / 0x7fffffff; };
const uni = (a, b) => a + (b - a) * rnd();

// ---- paquetes del MCU: seq16 y t_listo (ms desde el Iniciar, reloj del MCU) ----
const pk = fs.readFileSync(pkCsv, 'utf8').trim().split('\n').map((l) => l.split(',').map(Number));

// ---- relojes: el del Nodo deriva +40 ppm y tiene otro origen; el del navegador -30 ppm y otro origen ----
const NODO_T0_US = 987654321;              // esp_timer al Iniciar (us)
const nodoUs = (tMs) => NODO_T0_US + tMs * 1000 * (1 + 40e-6);
const NAV_T0 = 55555.5;                    // performance.now() al Iniciar (ms)
const navMs = (tMs) => NAV_T0 + tMs * (1 - 30e-6);

// ---- BLE: intervalo de conexion 45 ms; el paquete sale en el siguiente evento de conexion; a veces una
//      retransmision (+1 CI). Se pierden 3 paquetes en el aire y 2 en la cola del Nodo->WebSocket ----
const CI = 45, CI_PHASE = 17.3;
const lostAir = new Set([700, 2210, 3999]);   // indices de paquete
const lostWs = new Set([1500, 4100]);
const arrNodo = [];                            // [i, tNodo_ms(reloj real), L1_ms]
for (let i = 0; i < pk.length; i++) {
    const tReady = pk[i][1];
    let tx = CI_PHASE + Math.ceil((tReady + 1.5 - CI_PHASE) / CI) * CI;   // proximo evento de conexion
    if (rnd() < 0.03) tx += CI;                                            // retransmision
    const t = tx + uni(1.0, 2.5);                                          // aire + pila
    if (!lostAir.has(i)) arrNodo.push([i, t, t - tReady]);
}

// ---- nodo.log: formato de log_serial.py ----
const wall = (tMs) => {   // hora del PC: 2026-10-30T10:00:00.000 + t
    const d = new Date(Date.UTC(2026, 9, 30, 10, 0, 0) + Math.round(tMs));
    return d.toISOString().replace('Z', '').slice(0, 23);
};
const lines = [];
lines.push([-9000, '#PC,open,COM7']);
lines.push([-8000, '[WS] Cliente conectado #1 (total=1)']);
lines.push([-7900, '#TEST,on']);
lines.push([-500, '#SES,start,1793350800']);
for (const [i, t] of arrNodo) {
    // test_ble_flush_serial imprime cada 200 ms (tick del Broadcaster): la hora del PC es la del tick
    const tick = Math.ceil(t / 200) * 200 + 3;
    lines.push([tick, `R,${Math.round(nodoUs(t))},${pk[i][0]}`]);
}
for (let s = 10000; s < 900000; s += 10000) {
    lines.push([s + 7, `[main] BLE conectado=1, heap libre=154320, ECG descartados=0, ultimo paquete lento hace 412 ms`]);
}
lines.push([902500, '#SES,stop,1793350800']);
lines.sort((a, b) => a[0] - b[0]);
fs.writeFileSync('nodo.log', lines.map(([t, l]) => `${wall(t)}\t${l}`).join('\n') + '\n');

// ---- navegador: el test_mode.js REAL con un DOM minimo y un reloj simulado ----
let nowNav = 0;
const elem = () => ({ style: {}, innerHTML: '', textContent: '', addEventListener() {}, appendChild() {},
                      remove() {}, click() {}, querySelector: () => elem(), classList: { add() {} } });
Object.defineProperty(global, 'performance', { value: { now: () => nowNav, timeOrigin: 1793350000000 }, configurable: true, writable: true });
global.document = { body: elem(), createElement: elem, addEventListener() {} };
Object.defineProperty(global, 'navigator', { value: { userAgent: 'sim' }, configurable: true, writable: true });
const intervals = [];
global.setInterval = (fn, ms) => { intervals.push(fn); return intervals.length; };
global.clearInterval = () => {};
global.setTimeout = () => 0;
global.URL = { createObjectURL: () => '', revokeObjectURL() {} };
global.Blob = function Blob() {};
global.window = { addEventListener() {} };
eval(fs.readFileSync(testModeJs, 'utf8'));   // define window.__holterTest
const T = global.window.__holterTest;
if (!T) throw new Error('test_mode.js no definio window.__holterTest');

const sent = [];
const socket = { readyState: 1, send: (txt) => sent.push([nowNav, txt]), addEventListener() {} };
T.attach(socket);

// Mensajes que llegan al navegador, en orden de llegada:
//  - el Broadcaster del Nodo cada 200 ms manda en un JSON los paquetes llegados desde el tick anterior (hasta 8),
//    WiFi 3-9 ms;
//  - cada 1 s el navegador manda un ping; el Nodo responde con su reloj al recibirlo.
const msgs = [];   // [t_real_ms, tipo, dato]
const byTick = new Map();
for (const [i, t] of arrNodo) {
    if (lostWs.has(i)) continue;
    const tick = Math.ceil((t - 50) / 200) * 200 + 50;   // primer tick del Nodo (fase 50 ms) despues de la llegada
    if (!byTick.has(tick)) byTick.set(tick, []);
    byTick.get(tick).push([pk[i][0], t]);
}
const L2 = [];
for (const [tick, arr] of byTick) {
    const tm = tick + uni(3, 9);
    for (const [, t] of arr) L2.push(tm - t);
    msgs.push([tm, 'json', arr.map(([s]) => s)]);
}
for (let tp = -5000; tp < 905000; tp += 1000) {
    const up = rnd() < 0.15 ? uni(1.2, 1.6) : uni(2, 25), down = rnd() < 0.15 ? uni(1.2, 1.6) : uni(2, 25);
    msgs.push([tp, 'ping', null]);
    msgs.push([tp + up + down, 'pong', tp + up]);   // el Nodo marca su hora al recibir el ping
}
msgs.sort((a, b) => a[0] - b[0]);
let pingIdx = 0;
const pingIds = [];
for (const [t, kind, d] of msgs) {
    nowNav = navMs(t);
    if (kind === 'ping') {
        intervals[intervals.length - 1]();               // el setInterval de test_mode.js -> sendPing()
        pingIds.push(sent[sent.length - 1][1].split(',')[1]);
    } else if (kind === 'pong') {
        const id = pingIds[pingIdx++];
        T.onPong(nowNav, `P,${id},${Math.round(nodoUs(d))}`);
    } else {
        T.onTelemetry(nowNav, { ecg: [], ecg_seqs: d });
    }
}
fs.writeFileSync('nav.csv', T._csv());

// ---- verdad ----
const L1 = arrNodo.map(([, , l]) => l);
const recvNav = arrNodo.filter(([i]) => !lostWs.has(i)).length;
fs.writeFileSync('verdad_red.json', JSON.stringify({
    n_gen: pk.length, got_nodo: arrNodo.length, got_nav: recvNav,
    l1_min: Math.min(...L1), l1_median: L1.slice().sort((a, b) => a - b)[L1.length >> 1],
    l2_median: L2.slice().sort((a, b) => a - b)[L2.length >> 1],
}, null, 1));
console.log(`red: ${pk.length} paquetes, Nodo ${arrNodo.length}, navegador ${recvNav}, pings ${pingIdx}`);
