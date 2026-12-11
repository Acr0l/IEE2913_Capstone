'use strict';
// ============================================================
//  banco_sim.js — Holter de banco SIMULADO en el navegador (solo con ?sim=1). Sirve para probar el dashboard sin
//  hardware y para la prueba automática (Nodo/test/test_banco_dashboard.js).
//
//  Reemplaza al WebSocket del Nodo: responde las órdenes, publica el estado cada 500 ms, el JSON del Nodo cada 1 s
//  y líneas de log, codificado igual que el firmware (banco_proto.js). La tabla de parámetros es una COPIA de
//  MCU/banco/banco_params.h: si cambia allá, actualizarla aquí (el dashboard real la lee del Holter).
// ============================================================
(function () {
    const P = window.BancoProto;

    const PARAMS = [
        { id: 1, tipo: 2, grupo: 1, def: 2, min: 0, max: 2, nombre: 'Al perder el enlace', unidad: '', opc: 'Mantener|Parar bomba|Apagar y vaciar' },
        { id: 2, tipo: 1, grupo: 1, def: 3000, min: 500, max: 60000, nombre: 'Plazo sin keepalive del dashboard', unidad: 'ms', opc: '' },
        { id: 3, tipo: 1, grupo: 1, def: 500, min: 100, max: 5000, nombre: 'Periodo del estado', unidad: 'ms', opc: '' },
        { id: 4, tipo: 2, grupo: 1, def: 3, min: 1, max: 4, nombre: 'Nivel del log por BLE', unidad: '', opc: 'Error|Aviso|Info|Debug' },
        { id: 5, tipo: 2, grupo: 1, def: 1, min: 0, max: 1, nombre: 'PARO con SW1 o SW2 mantenido', unidad: '', opc: 'No|Sí' },
        { id: 6, tipo: 1, grupo: 1, def: 1000, min: 200, max: 10000, nombre: 'Tiempo mantenido para el PARO local', unidad: 'ms', opc: '' },
        { id: 7, tipo: 2, grupo: 1, def: 0, min: 0, max: 2, nombre: 'SW2: resistencia interna del pin', unidad: '', opc: 'Ninguna|Pull-up|Pull-down' },
        { id: 8, tipo: 2, grupo: 1, def: 1, min: 0, max: 1, nombre: 'SW2 presionado deja el pin en', unidad: '', opc: '0 V (botón a GND)|3,3 V (botón a 3,3 V)' },
        { id: 20, tipo: 0, grupo: 2, def: 100, min: 4, max: 100000, nombre: 'Frecuencia PWM de la bomba', unidad: 'Hz', opc: '' },
        { id: 21, tipo: 2, grupo: 2, def: 0, min: 0, max: 1, nombre: 'Polaridad PWM de la bomba', unidad: '', opc: 'Normal|Invertida' },
        { id: 22, tipo: 0, grupo: 2, def: 10, min: 4, max: 100000, nombre: 'Frecuencia PWM de la válvula', unidad: 'Hz', opc: '' },
        { id: 23, tipo: 2, grupo: 2, def: 1, min: 0, max: 1, nombre: 'Polaridad PWM de la válvula', unidad: '', opc: 'Normal|Invertida' },
        { id: 24, tipo: 2, grupo: 2, def: 0, min: 0, max: 1, nombre: 'Lógica de la válvula', unidad: '', opc: 'NA: energizada = sellada|NC: energizada = abierta' },
        { id: 25, tipo: 1, grupo: 2, def: 5000, min: 0, max: 120000, nombre: 'Válvula abierta antes de cortar el riel (apagar y vaciar)', unidad: 'ms', opc: '' },
        { id: 40, tipo: 0, grupo: 3, def: 80, min: 0, max: 3600, nombre: 'Cero del sensor de presión (DC a 0 mmHg)', unidad: 'mV', opc: '' },
        { id: 41, tipo: 0, grupo: 3, def: 1.4211, min: 0.1, max: 100, nombre: 'Pendiente del sensor de presión', unidad: 'mV/mmHg', opc: '' },
        { id: 42, tipo: 0, grupo: 3, def: 3, min: 1, max: 20, nombre: 'Relación del divisor de batería (pack / pin)', unidad: '', opc: '' },
    ];

    const enc = new TextEncoder();
    const f32 = (v) => { const a = new Float32Array(1); a[0] = v; return a[0]; };

    class FakeSocket {
        constructor() {
            this.readyState = 0;
            this.binaryType = 'arraybuffer';
            this.t0 = Date.now();
            this.vals = new Map(PARAMS.map((p) => [p.id, p.def]));
            this.st = { vcc: 0, div: 0, riel: 0, vccT: 0, rielT: 0, bomba: 0, sello: 0, ventEnd: 0, sw1: 0, sw2: 0, p1: 0, p2: 0 };
            this.ui = { led: 0, hz: 0, end: 0 };
            this.sen = { run: false, fs: 0, mask: 0, seq: 0, acc: 0, t: 0, prs: 0, perdidos: 0 };
            this.ecg = { on: false, lat: 0, t0: 0 };
            this.i2c = { found: 0, oled: 0, imu: 0, err: false, osf: true, rtcOff: -86400 * 365 * 3 };
            this.sd = { busy: false, op: 0, etapa: 0, errno: 0, ms: 0, files: [{ nombre: 'SYSTEM~1', dir: true }] };
            this.loss = { n: 0, tipo: 0, t: 0, acc: P.ACCION_NINGUNA };
            this.lastKa = 0;
            this.kaLost = false;
            this.closed = false;
            setTimeout(() => {
                this.readyState = 1;
                if (this.onopen) this.onopen();
                this._nodo();
                this._log(3, 'banco_main: Holter BANCO (simulado) listo: todo apagado');
            }, 10);
            this.timers = [setInterval(() => this._nodo(), 1000), setInterval(() => this._tick(), 100)];
            this.lastStatus = 0;
        }
        get up() { return Date.now() - this.t0; }
        close() { this.closed = true; this.timers.forEach(clearInterval); }

        send(d) {
            if (this.closed) return;
            if (typeof d === 'string') { if (d === 'k') this.lastKa = this.up; return; }
            const b = d instanceof Uint8Array ? d : new Uint8Array(d);
            setTimeout(() => this._cmd(b), 15);
        }

        // ---- salida ----
        _emit(ch, bytes) {
            if (this.closed || !this.onmessage) return;
            const out = new Uint8Array(bytes.length + 1);
            out[0] = ch;
            out.set(bytes, 1);
            this.onmessage({ data: out.buffer });
        }
        _nodo() {
            if (this.closed || !this.onmessage || this.readyState !== 1) return;
            this.onmessage({ data: JSON.stringify({ t: 'nodo', enlace: true, holter: 'SIM:00:00:00:00:01', rssi: -58, mtu: 247, caidas: 0, descartados: 0, clientes: 1, heap: 150000, uptime_s: Math.floor(this.up / 1000) }) });
        }
        _log(nivel, txt) {
            if (nivel > this.vals.get(4)) return;
            const w = new P.Writer().u8(nivel);
            const t = this.up >>> 0;
            w.u16(t & 0xFFFF).u16(t >>> 16);
            const b = w.bytes();
            const tb = enc.encode(txt);
            const out = new Uint8Array(b.length + tb.length);
            out.set(b);
            out.set(tb, b.length);
            this._emit(P.CH.LOG, out);
        }
        _resp(seq, op, rc, fill) {
            if (!seq) return;
            const w = new P.Writer().u8(seq).u8(op).u8(rc & 0xFF).u16(0);
            if (fill) fill(w);
            this._emit(P.CH.RESP, w.bytes());
        }

        // ---- actuadores ----
        _nc() { return this.vals.get(24) === 1; }
        _duty() { return this._nc() ? 1000 - this.st.sello : this.st.sello; }
        _active() { return this.st.riel || this.st.bomba > 0 || this._duty() > 0; }
        _rail(on) { if (on && !this.st.riel) this.st.rielT = this.up; this.st.riel = on ? 1 : 0; }
        _cancelVent() { if (this.st.ventEnd) { this.st.ventEnd = 0; this._log(3, 'banco_act: Vaciado cancelado por una orden manual'); } }
        _vent() {
            this.st.ventEnd = 0;
            this.st.bomba = 0;
            this.st.sello = 0;
            if (!this._nc()) { this._rail(false); this._log(3, 'banco_act: Apagar y vaciar: bomba 0, válvula abierta, riel apagado'); }
            else if (this.st.riel) { this.st.ventEnd = this.up + this.vals.get(25); this._log(3, 'banco_act: Apagar y vaciar: válvula NC abierta y luego riel apagado'); }
            else this._log(2, 'banco_act: Apagar y vaciar: válvula NC con el riel apagado, queda cerrada');
        }
        _onLoss(tipo) {
            const pol = this.vals.get(1);
            const active = this._active();
            this.loss = { n: this.loss.n + 1, tipo, t: Math.floor(this.up / 1000), acc: active ? pol : P.ACCION_NINGUNA };
            if (!active) return;
            this._log(2, `banco_core: Pérdida del keepalive con actuadores activos: política «${P.POLITICA_TXT[pol]}»`);
            if (pol === 1) this.st.bomba = 0;
            if (pol === 2) this._vent();
        }
        _tick() {
            if (this.closed || this.readyState !== 1) return;
            if (this.st.ventEnd && this.up >= this.st.ventEnd) { this.st.ventEnd = 0; this._rail(false); this._log(3, 'banco_act: Vaciado terminado: riel apagado'); }
            const kaAge = this.up - this.lastKa;
            if (kaAge <= this.vals.get(2)) this.kaLost = false;
            else if (!this.kaLost && this._active()) { this.kaLost = true; this._onLoss(P.PERDIDA.KEEPALIVE); }
            if (this.ui.end && this.up >= this.ui.end) { this.ui.hz = 0; this.ui.end = 0; }
            this._signals();
            if (this.up - this.lastStatus >= this.vals.get(3)) { this.lastStatus = this.up; this._status(); }
        }

        // ---- señales simuladas: ECG a 72 lpm, presión según bomba/válvula, AC con oscilaciones ----
        _signals() {
            const s = this.sen;
            const dt = 0.1;
            // Presión del manguito: sube con la bomba si la válvula sella y hay riel; si no, se vacía.
            const sealed = this.st.riel && this._duty() > 0 && !this._nc() || (this._nc() && this._duty() === 0 && this.st.riel);
            if (this.st.riel && this.st.bomba > 0 && sealed) s.prs = Math.min(300, s.prs + this.st.bomba / 1000 * 25 * dt);
            else if (!sealed) s.prs = Math.max(0, s.prs - 40 * dt);
            if (!s.run) return;
            const nch = [1, 2, 4, 8, 16].filter((b) => s.mask & b).length;
            const per = Math.max(1, Math.min(Math.ceil(s.fs / 10), Math.floor((197 - 11) / (2 * nch))));
            s.acc += s.fs * dt;
            const toCode = (mv) => Math.max(0, Math.min(16383, Math.round(mv * 16384 / 3600)));
            while (s.acc >= per) {
                s.acc -= per;
                const w = new P.Writer().u8(P.STREAM_SEN).u16(s.seq & 0xFFFF);
                const t = this.up >>> 0;
                w.u16(t & 0xFFFF).u16(t >>> 16).u16(s.fs).u8(s.mask).u8(per);
                for (let i = 0; i < per; i++) {
                    const ph0 = (s.t * 1.2) % 1;
                    s.t += 1 / s.fs;
                    const ph = (s.t * 1.2) % 1;
                    const rNow = ph0 < 0.3 && ph >= 0.3;
                    const ecg = 1650 + 600 * Math.exp(-((ph - 0.3) ** 2) / 0.0003) - 120 * Math.exp(-((ph - 0.36) ** 2) / 0.0004) + 80 * Math.exp(-((ph - 0.6) ** 2) / 0.003);
                    const dc = this.vals.get(40) + this.vals.get(41) * s.prs;
                    const ac = 1650 + (s.prs > 40 && s.prs < 160 ? 120 * Math.sin(2 * Math.PI * 1.2 * s.t) : 3 * Math.sin(2 * Math.PI * 7 * s.t));
                    if (s.mask & 1) w.u16(toCode(ecg));
                    if (s.mask & 2) w.u16(toCode(dc));
                    if (s.mask & 4) w.u16(toCode(ac));
                    if (s.mask & 8) w.u16(Math.max(0, Math.min(16383, Math.round((ecg - 1650) * 16384 / 3600) + 8192)));
                    if (s.mask & 16) w.u16(rNow ? 1 : 0);
                    if (rNow && this.ecg.on) this.ecg.lat++;
                }
                s.seq++;
                this._emit(P.CH.STREAM, w.bytes());
            }
        }

        _status() {
            const w = new P.Writer().u8(P.VERSION);
            const u32 = (wr, v) => wr.u16(v & 0xFFFF).u16((v >>> 16) & 0xFFFF);
            const blk = (etapa, estado, ind, fill) => {
                const b = new P.Writer().u8(estado).u16(ind);
                fill(b);
                w.u8(etapa).u8(b.b.length);
                w.b.push(...b.b);
            };
            u32(w, this.up >>> 0);
            const s = this.st;
            const up = Math.floor(this.up / 1000);
            const kaAge = this.lastKa ? this.up - this.lastKa : 0xFFFF;
            const kaExp = kaAge > this.vals.get(2);
            blk(P.ETAPA.SYS, P.EST.ENCENDIDA, (this._active() && kaExp) ? P.IND.SYS_SIN_KEEPALIVE : 0, (b) => {
                u32(b, up); u32(b, 0x08);
                b.u8(this.vals.get(1)).u16(Math.min(kaAge, 0xFFFF)).u16(this.loss.n).u8(this.loss.tipo);
                u32(b, this.loss.t); b.u8(this.loss.acc).u8(1).u16(0);
            });
            blk(P.ETAPA.ALIM, (s.vcc || s.div || s.riel) ? 1 : 0, 0, (b) => {
                b.u8(s.vcc).u8(s.div).u8(s.riel);
                u32(b, s.vcc ? Math.floor((this.up - s.vccT) / 1000) : 0);
                u32(b, s.riel ? Math.floor((this.up - s.rielT) / 1000) : 0);
            });
            let ind = 0;
            if ((s.bomba || this._duty()) && !s.riel) ind |= P.IND.ACT_SIN_RIEL;
            if (s.ventEnd) ind |= P.IND.ACT_VACIANDO;
            blk(P.ETAPA.ACT, this._active() ? 1 : 0, ind, (b) => {
                b.u16(s.bomba).u16(s.sello).u16(this._duty()).u8(this.vals.get(24)).u8(this.vals.get(21)).u8(this.vals.get(23));
                b.f32(this.vals.get(20)).f32(this.vals.get(22));
                u32(b, s.ventEnd ? Math.max(0, s.ventEnd - this.up) : 0);
            });
            blk(P.ETAPA.IO, (s.sw1 || s.sw2) ? 1 : 0, 0, (b) => b.u8(s.sw1).u8(s.sw2).u16(s.p1).u16(s.p2));
            const ui = this.ui;
            blk(P.ETAPA.UI, (ui.led || ui.hz) ? 1 : 0, 0, (b) => b.u8(ui.led).u16(ui.hz).u16(!ui.hz ? 0 : ui.end ? Math.max(0, ui.end - this.up) : 0xFFFF));
            const sn = this.sen;
            const mv = (x) => Math.round(x);
            const dcmv = this.vals.get(40) + this.vals.get(41) * sn.prs;
            blk(P.ETAPA.SEN, sn.run ? 1 : 0, 0, (b) => {
                b.u8(sn.run ? 1 : 0).u16(sn.run ? sn.fs : 0).u8(sn.run ? sn.mask : 0).u8(0).u8(0).u16(sn.perdidos);
                b.u16(sn.run && (sn.mask & 1) ? 1650 : 0).u16(sn.run && (sn.mask & 2) ? mv(dcmv) : 0).u16(sn.run && (sn.mask & 4) ? 1650 : 0);
                const mm = sn.run && (sn.mask & 2) ? Math.round((mv(dcmv) - this.vals.get(40)) / this.vals.get(41) * 10) : 0;
                b.u16(mm & 0xFFFF);
            });
            const ec = this.ecg;
            const ecgOn = sn.run && (sn.mask & 1) && sn.fs === 250;
            const aprende = ecgOn && this.up - ec.t0 < 2000;
            const fc = ecgOn && ec.lat >= 4 ? 72 : 0;
            blk(P.ETAPA.ECG, !ecgOn ? 0 : fc ? 3 : 2, 0, (b) => {
                b.u8(ecgOn ? 1 : 0).u16(fc); u32(b, ec.lat); b.u16(ec.lat >= 2 ? 833 : 0).u16(0).u16(ecgOn && !aprende ? 152 : 0);
                u32(b, ecgOn ? 715000 : 0); b.u8(aprende ? 0x04 : 0);
            });
            const i2 = this.i2c;
            blk(P.ETAPA.I2C, s.vcc ? 1 : 0, (i2.err ? P.IND.I2C_ERR : 0) | (i2.osf ? P.IND.I2C_OSF : 0), (b) => b.u8(s.vcc).u8(i2.found).u8(i2.oled).u8(i2.imu));
            const sd = this.sd;
            blk(P.ETAPA.SD, sd.busy ? 2 : !sd.op ? 0 : sd.errno ? 4 : 3, 0, (b) => { b.u8(sd.busy ? 1 : 0).u8(sd.op).u8(sd.etapa).u16(sd.errno & 0xFFFF); u32(b, sd.ms); });
            this._emit(P.CH.STATUS, w.bytes());
        }

        // ---- órdenes ----
        _cmd(b) {
            if (b.length < 2) return;
            const seq = b[0];
            const op = b[1];
            const r = new P.Reader(b, 2);
            const ok = (fill) => { this._resp(seq, op, 0, fill); this.lastStatus = 0; };
            try {
                switch (op) {
                    case P.OP.PARO: this._log(2, 'banco_core: PARO desde el dashboard'); this._vent(); this.ui.hz = 0; this.ui.end = 0; return ok();
                    case P.OP.KEEPALIVE: this.lastKa = this.up; return undefined;
                    case P.OP.STATUS: return ok();
                    case P.OP.SYS_INFO: return ok((w) => {
                        w.u8(P.VERSION).u8(2).u8(4).u8(0).u16(0x08).u16(0);
                        w.u16(this.up & 0xFFFF).u16(this.up >>> 16).u16(PARAMS.length);
                        w.b.push(...enc.encode('banco SIMULADO'), 0);
                    });
                    case P.OP.PARAM_INFO: {
                        const idx = r.u16();
                        const p = PARAMS[idx];
                        if (!p) return this._resp(seq, op, P.RC.ARG);
                        return ok((w) => {
                            w.u16(idx).u16(p.id).u8(p.tipo).u8(p.grupo).f32(p.def).f32(p.min).f32(p.max);
                            for (const t of [p.nombre, p.unidad, p.opc]) w.b.push(...enc.encode(t), 0);
                        });
                    }
                    case P.OP.PARAM_GET: {
                        const id = r.u16();
                        if (!this.vals.has(id)) return this._resp(seq, op, P.RC.ARG);
                        return ok((w) => w.u16(id).f32(this.vals.get(id)));
                    }
                    case P.OP.PARAM_SET: {
                        const id = r.u16();
                        let v = r.f32();
                        const p = PARAMS.find((x) => x.id === id);
                        if (!p || !Number.isFinite(v)) return this._resp(seq, op, P.RC.ARG);
                        if (p.tipo !== 0) v = Math.round(v);
                        v = f32(Math.min(p.max, Math.max(p.min, v)));
                        this.vals.set(id, v);
                        this._log(3, `banco_core: Parámetro ${id} = ${v}`);
                        return ok((w) => w.u16(id).f32(v));
                    }
                    case P.OP.PARAM_DEFAULTS:
                        for (const p of PARAMS) this.vals.set(p.id, p.def);
                        return ok();
                    case P.OP.VCC: {
                        const on = r.u8() ? 1 : 0;
                        if (on && !this.st.vcc) this.st.vccT = this.up;
                        this.st.vcc = on;
                        if (!on) { this.i2c.oled = 0; this.i2c.osf = true; }
                        return ok();
                    }
                    case P.OP.BATT_DIV: this.st.div = r.u8() ? 1 : 0; return ok();
                    case P.OP.RAIL: this._cancelVent(); this._rail(!!r.u8()); this._log(3, `banco_act: Riel de actuadores (P0.09) ${this.st.riel ? 'ENCENDIDO' : 'apagado'}`); return ok();
                    case P.OP.PUMP: {
                        const v = r.u16();
                        if (v > 1000) return this._resp(seq, op, P.RC.ARG);
                        this._cancelVent();
                        this.st.bomba = v;
                        return ok();
                    }
                    case P.OP.VALVE: {
                        const modo = r.u8();
                        const v = r.u16();
                        if (v > 1000 || modo > 1) return this._resp(seq, op, P.RC.ARG);
                        this._cancelVent();
                        this.st.sello = modo === 0 ? v : (this._nc() ? 1000 - v : v);
                        return ok();
                    }
                    case P.OP.ACT_ZERO: this._cancelVent(); this.st.bomba = 0; this.st.sello = 0; return ok();
                    case P.OP.VENT: this._vent(); return ok();
                    case P.OP.LED_ROJO: this.ui.led = r.u8() ? 1 : 0; this._log(3, `banco_ui: LED rojo (P1.06) ${this.ui.led ? 'ENCENDIDO' : 'apagado'}`); return ok();
                    case P.OP.BUZZER: {
                        const hz = r.u16();
                        const ms = r.u16();
                        if (hz && (hz < 20 || hz > 20000)) return this._resp(seq, op, P.RC.ARG);
                        this.ui.hz = hz;
                        this.ui.end = hz && ms ? this.up + ms : 0;
                        return ok();
                    }
                    case P.OP.SEN_START: {
                        const fs = r.u16();
                        const mask = r.u8();
                        if (fs < 50 || fs > 500 || !(mask & 7) || mask > 0x1F) return this._resp(seq, op, P.RC.ARG);
                        if ((mask & 0x18) && (!(mask & 1) || fs !== 250)) return this._resp(seq, op, P.RC.ARG);
                        const nch = [1, 2, 4, 8, 16].filter((b2) => mask & b2).length;
                        Object.assign(this.sen, { run: true, fs, mask, acc: 0 });
                        this.ecg = { on: (mask & 1) && fs === 250, lat: 0, t0: this.up };
                        const per = Math.max(1, Math.min(Math.ceil(fs / 10), Math.floor((197 - 11) / (2 * nch))));
                        this._log(3, `banco_sen: Señales: ${fs} Hz, ${per} muestras por mensaje`);
                        return ok((w) => w.u16(fs).u8(mask).u8(per));
                    }
                    case P.OP.SEN_STOP: this.sen.run = false; return ok();
                    case P.OP.PRS_CERO: {
                        if (!this.sen.run || !(this.sen.mask & 2)) return this._resp(seq, op, P.RC.TIMEOUT);
                        const v = f32(this.vals.get(40) + this.vals.get(41) * this.sen.prs);
                        this.vals.set(40, v);
                        return ok((w) => w.f32(v));
                    }
                    case P.OP.I2C_SCAN:
                    case P.OP.BATT_READ:
                    case P.OP.RTC_READ:
                    case P.OP.RTC_SET:
                    case P.OP.IMU_READ:
                    case P.OP.OLED:
                    case P.OP.I2C_RECOVER:
                        return this._i2c(seq, op, r, ok);
                    case P.OP.I2C_LINEAS: {
                        const modo = r.u8();
                        if (modo > 2) return this._resp(seq, op, P.RC.ARG);
                        const con = this.st.vcc && modo !== 1 ? 1 : 0;
                        return ok((w) => w.u8(modo).u8(con).u16(this.st.vcc ? 1000 : 0).u16(this.st.vcc ? 1000 : 0).u16(0).u16(0).u32(1843200).u16(221));
                    }
                    case P.OP.SD_INFO:
                    case P.OP.SD_TEST:
                    case P.OP.SD_BIN:
                    case P.OP.SD_LIST:
                    case P.OP.SD_BORRAR:
                        return this._sdCmd(seq, op, r);
                    default: return this._resp(seq, op, P.RC.OP);
                }
            } catch (e) {
                return this._resp(seq, op, P.RC.ARG);
            }
        }

        _i2c(seq, op, r, ok) {
            const i2 = this.i2c;
            if (!this.st.vcc) { i2.err = true; return this._resp(seq, op, P.RC.HW); }
            i2.err = false;
            const rtcFill = (w) => {
                const d = new Date(Date.now() + i2.rtcOff * 1000);
                w.u8(d.getSeconds()).u8(d.getMinutes()).u8(d.getHours()).u8(((d.getDay() + 6) % 7) + 1).u8(d.getDate()).u8(d.getMonth() + 1);
                w.u16(d.getFullYear()).u8(i2.osf ? 1 : 0).u16(2475).u8(0x1C).u8(i2.osf ? 0x88 : 0x08);
            };
            switch (op) {
                case P.OP.I2C_SCAN:
                    i2.found = 0x0F; i2.imu = 0x6A;
                    return ok((w) => w.u8(5).u8(0x3C).u8(0x48).u8(0x57).u8(0x68).u8(0x6A));
                case P.OP.BATT_READ: {
                    const vpin = this.st.div ? 8.2 / 3 : 0.002;
                    const raw = Math.round(vpin / (4.096 / 32768));
                    return ok((w) => w.u16(raw & 0xFFFF).u16(0xC383).f32(vpin).f32(vpin * this.vals.get(42)));
                }
                case P.OP.RTC_READ: return ok(rtcFill);
                case P.OP.RTC_SET: {
                    const d = { anio: r.u16(), mes: r.u8(), dia: r.u8(), hora: r.u8(), min: r.u8(), seg: r.u8() };
                    i2.rtcOff = Math.round((new Date(d.anio, d.mes - 1, d.dia, d.hora, d.min, d.seg) - Date.now()) / 1000);
                    i2.osf = false;
                    return ok(rtcFill);
                }
                case P.OP.IMU_READ: return ok((w) => w.u8(0x6A).u8(0x69).u16(120).u16(0xFFFF & -60).u16(16390).u16(14).u16(0xFFFF & -9).u16(3).u16(96));
                case P.OP.OLED: { i2.oled = r.u8() ? 1 : 0; return ok(); }
                default: return ok();
            }
        }

        _sdCmd(seq, op, r) {
            const sd = this.sd;
            if (sd.busy) return this._resp(seq, op, P.RC.BUSY);
            let arg = 0;
            let name = '';
            if (op === P.OP.SD_TEST || op === P.OP.SD_BIN) arg = r.u16();
            if (op === P.OP.SD_BORRAR) name = r.cstr();
            if ((op === P.OP.SD_TEST && (arg < 1 || arg > 4096)) || (op === P.OP.SD_BIN && (arg < 1 || arg > 600))) return this._resp(seq, op, P.RC.ARG);
            sd.busy = true;
            const t0 = this.up;
            const dur = op === P.OP.SD_BIN ? Math.min(3000, arg * 100) : op === P.OP.SD_TEST ? 300 + arg : 200;
            setTimeout(() => {
                if (this.closed) return;
                sd.busy = false;
                sd.op = op;
                let rc = 0;
                let fill;
                if (!this.st.vcc) {
                    rc = P.RC.HW; sd.etapa = 8; sd.errno = -108;
                    fill = (w) => w.u8(8);
                } else {
                    sd.etapa = 0; sd.errno = 0;
                    const libre = 1870;
                    switch (op) {
                        case P.OP.SD_INFO: fill = (w) => { w.u8(0); w.u16(0xF000).u16(0x3A); w.u16(512).u16(0); w.u16(1884).u16(0); w.u16(libre).u16(0); }; break;
                        case P.OP.SD_TEST: fill = (w) => { w.u8(0).u16(arg); const wr = 40 + arg * 4; w.u16(wr).u16(0); w.u16(Math.round(wr / 2)).u16(0); w.u16(0).u16(0); w.u16(libre).u16(0); };
                            if (!sd.files.find((f) => f.nombre === 'BANCO.TST')) sd.files.push({ nombre: 'BANCO.TST', bytes: arg * 1024, dir: false });
                            break;
                        case P.OP.SD_BIN: {
                            let i = 1;
                            while (sd.files.find((f) => f.nombre === `BANCO${String(i).padStart(2, '0')}.BIN`)) i++;
                            const nombre = `BANCO${String(i).padStart(2, '0')}.BIN`;
                            const tr = 2 + arg + Math.ceil(arg / 2.4);
                            sd.files.push({ nombre, bytes: tr * 512, dir: false });
                            fill = (w) => { w.u8(0).u16(tr).u16(0).u16((tr * 512) & 0xFFFF).u16((tr * 512) >>> 16).u16(dur).u16(0).cstr(nombre); };
                            break;
                        }
                        case P.OP.SD_LIST: fill = (w) => {
                            w.u8(0).u8(sd.files.length);
                            for (const f of sd.files) { const b = f.dir ? 0xFFFFFFFF : f.bytes; w.u16(b & 0xFFFF).u16(b >>> 16).cstr(f.nombre); }
                        }; break;
                        default: {
                            const k = sd.files.findIndex((f) => f.nombre === name);
                            if (k < 0 || !/^BANCO/i.test(name)) { rc = P.RC.ARG; sd.errno = -22; fill = (w) => w.u8(0); }
                            else { sd.files.splice(k, 1); fill = (w) => w.u8(0); }
                        }
                    }
                }
                sd.ms = this.up - t0;
                this._resp(seq, op, rc, fill);
                this.lastStatus = 0;
            }, dur);
            this.lastStatus = 0;
            return undefined;
        }

        // Para la prueba automática: simular una pulsación de SW1/SW2.
        pressButton(n, down) {
            const k = n === 1 ? 'sw1' : 'sw2';
            if (down && !this.st[k]) this.st[n === 1 ? 'p1' : 'p2']++;
            this.st[k] = down ? 1 : 0;
            this.lastStatus = 0;
        }
    }

    window.BancoSim = { FakeSocket, PARAMS };
})();
