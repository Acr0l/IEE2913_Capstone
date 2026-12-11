'use strict';
// ============================================================
//  test_mode.js — Modo prueba del dashboard (validación cuantitativa, PROTOCOLO_VALIDACION.md §5, §7 y §8.2).
//
//  Se carga SOLO con ?test=1 en la URL (app.js, startWebSocket). Sin eso el dashboard no lo ve.
//  Mientras esta pestaña está abierta:
//    - cada 1 s manda "p,<id>" por el WebSocket; el Nodo responde "P,<id>,<t_us>" con su reloj (µs). Con la ida
//      (t_send) y la vuelta (t_recv) se estima el desfase entre el reloj del navegador y el del Nodo
//      (Cristian / NTP: se usan las muestras de RTT mínimo, ver python/validacion/ble.py);
//    - el Nodo agrega "ecg_seqs" al JSON (contador del Holter de cada paquete del lote) y se registra la hora
//      de llegada de cada mensaje (performance.now(): monótono, no lo corrige el NTP del sistema);
//    - los pings ENCIENDEN el modo prueba del Nodo, que se apaga solo 10 s después del último.
//  Botón "Descargar CSV": columnas kind,id,t_send_ms,t_recv_ms,t_nodo_us,seq
//      ping  id, t_send_ms, t_recv_ms, t_nodo_us     (un ping respondido)
//      rx    t_recv_ms, seq                          (un paquete del Holter llegó al navegador)
//      ws    t_recv_ms, id = 1 abierto / 0 cerrado   (estado del WebSocket)
//  Los tiempos *_ms son performance.now() de esta pestaña. Mantener la pestaña EN PRIMER PLANO (en segundo
//  plano el navegador espacia los temporizadores) y no recargarla (los datos están en memoria).
// ============================================================
(function () {
    const PING_MS = 1000;
    const NO_PONG_WARN_MS = 5000;

    const rows = [];          // líneas del CSV (sin encabezado)
    const pending = new Map(); // id -> t_send
    let nextId = 1;
    let ws = null;
    let timer = null;
    let nRx = 0, nPing = 0, nPong = 0;
    let rttMin = Infinity;
    let firstPingAt = null;
    let downloaded = true;

    const f3 = (x) => x.toFixed(3);

    // ---- Panel ----
    const panel = document.createElement('div');
    panel.id = 'test-panel';
    panel.style.cssText = 'position:fixed;right:12px;bottom:12px;z-index:9999;max-width:min(92vw,360px);' +
        'background:#111;color:#fff;font:12px/1.4 system-ui,sans-serif;padding:8px 10px;border-radius:8px;' +
        'box-shadow:0 2px 10px rgba(0,0,0,.35);opacity:.92';
    panel.innerHTML = '<b>MODO PRUEBA</b> <span id="test-stats"></span><div id="test-warn" style="color:#ffb3b3"></div>' +
        '<button id="test-dl" type="button" style="margin-top:6px">Descargar CSV de prueba</button>' +
        '<div style="opacity:.75;margin-top:4px">Pestaña en primer plano; no recargar.</div>';
    const mount = () => document.body.appendChild(panel);
    if (document.body) mount(); else document.addEventListener('DOMContentLoaded', mount);
    const statsEl = () => panel.querySelector('#test-stats');
    const warnEl = () => panel.querySelector('#test-warn');

    function refresh() {
        const rtt = Number.isFinite(rttMin) ? `${rttMin.toFixed(1)} ms` : '--';
        statsEl().textContent = `· paquetes ${nRx} · pings ${nPong}/${nPing} · RTT mín ${rtt}`;
        const silent = firstPingAt !== null && nPong === 0 && performance.now() - firstPingAt > NO_PONG_WARN_MS;
        warnEl().textContent = silent ? 'Modo prueba no disponible: el Nodo no responde los pings (firmware sin soporte).' : '';
    }

    function csvText() {
        const head = [
            '# holter_test_nav v1',
            `# time_origin_ms,${f3(performance.timeOrigin || 0)}`,
            `# user_agent,${(navigator.userAgent || '').replace(/[\r\n,]/g, ' ')}`,
            'kind,id,t_send_ms,t_recv_ms,t_nodo_us,seq',
        ];
        return head.concat(rows).join('\n') + '\n';
    }

    function download() {
        const blob = new Blob([csvText()], { type: 'text/csv' });
        const d = new Date();
        const p2 = (n) => String(n).padStart(2, '0');
        const name = `prueba_nav_${d.getFullYear()}${p2(d.getMonth() + 1)}${p2(d.getDate())}_` +
            `${p2(d.getHours())}${p2(d.getMinutes())}${p2(d.getSeconds())}.csv`;
        const a = document.createElement('a');
        a.href = URL.createObjectURL(blob);
        a.download = name;
        document.body.appendChild(a);
        a.click();
        setTimeout(() => { URL.revokeObjectURL(a.href); a.remove(); }, 1000);
        downloaded = true;
    }
    panel.addEventListener('click', (e) => { if (e.target && e.target.id === 'test-dl') download(); });
    window.addEventListener('beforeunload', (e) => {
        if (!downloaded && rows.length > 0) { e.preventDefault(); e.returnValue = ''; }
    });

    function sendPing() {
        if (!ws || ws.readyState !== 1) return;
        const id = nextId++;
        const t = performance.now();
        pending.set(id, t);
        if (pending.size > 120) pending.delete(pending.keys().next().value);   // pings perdidos: no crecer sin fin
        if (firstPingAt === null) firstPingAt = t;
        try { ws.send(`p,${id}`); nPing++; } catch (_) { pending.delete(id); }
        refresh();
    }

    window.__holterTest = {
        attach(socket) {
            ws = socket;
            if (timer) clearInterval(timer);
            timer = setInterval(sendPing, PING_MS);
            socket.addEventListener('open', () => { rows.push(`ws,1,,${f3(performance.now())},,`); sendPing(); });
            socket.addEventListener('close', () => { rows.push(`ws,0,,${f3(performance.now())},,`); });
        },
        onPong(tRecv, text) {
            const m = /^P,(\d+),(-?\d+)$/.exec(text);
            if (!m) return;
            const id = Number(m[1]);
            const tSend = pending.get(id);
            if (tSend === undefined) return;
            pending.delete(id);
            nPong++;
            rttMin = Math.min(rttMin, tRecv - tSend);
            rows.push(`ping,${id},${f3(tSend)},${f3(tRecv)},${m[2]},`);
            downloaded = false;
            refresh();
        },
        onTelemetry(tRecv, data) {
            if (!data || !Array.isArray(data.ecg_seqs) || data.ecg_seqs.length === 0) return;
            const t = f3(tRecv);
            for (const s of data.ecg_seqs) {
                if (typeof s === 'number') { rows.push(`rx,,,${t},,${s}`); nRx++; }
            }
            downloaded = false;
            if ((nRx % 25) === 0) refresh();
        },
        // Para las pruebas (test/test_dashboard.js).
        _csv: csvText,
    };
    refresh();
})();
