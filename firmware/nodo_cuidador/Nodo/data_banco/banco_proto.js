'use strict';
// ============================================================
//  banco_proto.js — Espejo en el navegador de MCU/banco/banco_proto.h (protocolo del firmware de banco).
//
//  Decodifica lo que el Holter notifica (respuestas, estado, log) y arma las órdenes. Se verifica contra el
//  vector que genera el firmware real (MCU: make -C tests banco -> Nodo/test/fixtures/banco_vector.json) con
//  Nodo/test/test_banco_proto.js. Si se cambia el formato en un lado, hay que cambiarlo en el otro.
//  Funciona en el navegador (global BancoProto) y en Node (module.exports).
// ============================================================
(function (root) {
    const P = {
        VERSION: 2,
        CMD_MAX: 64,
        CH: { RESP: 1, STATUS: 2, STREAM: 3, LOG: 4 },
        OP: {
            PARO: 0x00, KEEPALIVE: 0x01, STATUS: 0x02, SYS_INFO: 0x03,
            PARAM_INFO: 0x04, PARAM_GET: 0x05, PARAM_SET: 0x06, PARAM_DEFAULTS: 0x07,
            VCC: 0x10, BATT_DIV: 0x11, RAIL: 0x12,
            PUMP: 0x20, VALVE: 0x21, ACT_ZERO: 0x22, VENT: 0x23,
            LED_ROJO: 0x30, BUZZER: 0x31,
            SEN_START: 0x40, SEN_STOP: 0x41, PRS_CERO: 0x42,
            I2C_SCAN: 0x50, BATT_READ: 0x51, RTC_READ: 0x52, RTC_SET: 0x53, IMU_READ: 0x54, OLED: 0x55, I2C_RECOVER: 0x56, I2C_LINEAS: 0x57,
            SD_INFO: 0x60, SD_TEST: 0x61, SD_BIN: 0x62, SD_LIST: 0x63, SD_BORRAR: 0x64,
        },
        RC: { OK: 0, ARG: -1, OP: -2, HW: -3, BUSY: -4, TIMEOUT: -5, IO: -6, NODO: -7 },
        EST: { APAGADA: 0, ENCENDIDA: 1, EN_CURSO: 2, OK: 3, FALLA: 4, SIN_RESPUESTA: 5 },
        ETAPA: { SYS: 0x01, ALIM: 0x02, ACT: 0x03, IO: 0x04, UI: 0x05, SEN: 0x06, I2C: 0x07, SD: 0x08, ECG: 0x09 },
        IND: {
            SYS_SIN_KEEPALIVE: 0x0001, SYS_LOG_PERDIDO: 0x0002,
            ALIM_I2C_ERR: 0x0001, ALIM_SPI_ERR: 0x0002,
            ACT_SIN_RIEL: 0x0001, ACT_PWM_ERR: 0x0002, ACT_VACIANDO: 0x0004,
            UI_PWM_ERR: 0x0001,
            SEN_SAT: 0x0001, SEN_ADC_ERR: 0x0002, SEN_LEADOFF: 0x0004,
            I2C_ERR: 0x0001, I2C_OSF: 0x0002,
            ECG_LEADOFF: 0x0001, ECG_SAT: 0x0002, ECG_RUIDO: 0x0004,
        },
        SEN: { ECG: 0x01, PDC: 0x02, PAC: 0x04, ECGF: 0x08, ECGR: 0x10, HW: 0x07, ALL: 0x1F, ECG_FS: 250, FS_MIN: 50, FS_MAX: 500, FULL_MV: 3600, CODES: 16384 },
        ECG_F: { LEADOFF: 0x01, SAT: 0x02, APRENDE: 0x04, RUIDO: 0x08, SALTO: 0x10 },
        ECG_F_CENTRO: 8192,
        STREAM_SEN: 1,
        I2C_BIT: { OLED: 0x01, ADS: 0x02, RTC: 0x04, IMU: 0x08 },
        OLED: { OFF: 0, PRUEBA: 1, LLENO: 2, TEXTO: 3 },
        SD_KB_MAX: 4096,
        PERDIDA: { NINGUNA: 0, BLE: 1, KEEPALIVE: 2 },
        POLITICA: { MANTENER: 0, PARAR_BOMBA: 1, APAGAR: 2 },
        ACCION_NINGUNA: 0xFF,
        PTYPE: { FLOAT: 0, INT: 1, ENUM: 2 },
        GRUPO: { SYS: 1, ACT: 2, SEN: 3 },
    };

    P.RC_TXT = {
        0: 'OK', '-1': 'argumentos inválidos', '-2': 'orden no implementada en este firmware',
        '-3': 'periférico o driver no disponible', '-4': 'ocupado', '-5': 'tiempo agotado',
        '-6': 'error del periférico', '-7': 'no llegó al Holter (sin enlace)',
    };
    P.EST_TXT = ['apagada', 'encendida', 'en curso', 'OK', 'FALLA', 'sin respuesta'];
    P.PERDIDA_TXT = ['ninguna', 'enlace BLE caído', 'sin keepalive del dashboard'];
    P.POLITICA_TXT = ['mantener', 'parar bomba', 'apagar y vaciar'];
    P.LOG_TXT = { 1: 'ERR', 2: 'AVI', 3: 'INF', 4: 'DBG' };
    P.GRUPO_TXT = { 1: 'Sistema', 2: 'Actuadores', 3: 'Sensores' };
    P.SD_ETAPA_TXT = ['ninguna', 'init de la tarjeta (SPI)', 'montaje FAT', 'apertura', 'escritura', 'lectura',
        'comparación', 'adquisición (SAADC)', 'VCC apagado'];
    P.I2C_NOMBRES = { 0x3C: 'OLED SSD1306', 0x3D: 'OLED (dir. alternativa)', 0x48: 'ADS1015/ADS1115 (batería)',
        0x68: 'RTC DS3231', 0x57: 'EEPROM del módulo RTC', 0x6A: 'IMU LSM6DS3', 0x6B: 'IMU LSM6DS3' };
    P.SEN_TXT = { 1: 'ECG', 2: 'presión DC', 4: 'presión AC', 8: 'ECG filtrado', 16: 'marcas R' };
    P.codeToMv = (c) => c * P.SEN.FULL_MV / P.SEN.CODES;
    P.OP_TXT = {};
    for (const k of Object.keys(P.OP)) P.OP_TXT[P.OP[k]] = k;

    // Causa del reinicio (bits de hwinfo de Zephyr, RESET_*).
    const RESET_BITS = [
        [0, 'pin de reset (SW3)'], [1, 'software'], [2, 'caída de tensión'], [3, 'encendido'], [4, 'watchdog'],
        [5, 'depurador'], [6, 'seguridad'], [7, 'despertar de bajo consumo'], [8, 'bloqueo de CPU'],
        [9, 'paridad'], [10, 'PLL'], [11, 'reloj'], [12, 'hardware'], [13, 'usuario'], [14, 'temperatura'],
        [15, 'bootloader'], [16, 'flash'],
    ];
    P.resetCauseText = function (bits) {
        if (!bits) return 'sin dato (encendido en frío)';
        const out = [];
        for (const [b, t] of RESET_BITS) if (bits & (1 << b)) out.push(t);
        return out.length ? out.join(', ') : '0x' + bits.toString(16);
    };

    const utf8 = new TextDecoder('utf-8');

    class Reader {
        constructor(u8, off) {
            this.u = u8;
            this.dv = new DataView(u8.buffer, u8.byteOffset, u8.byteLength);
            this.o = off || 0;
        }
        get left() { return this.u.length - this.o; }
        need(n) { if (this.o + n > this.u.length) throw new RangeError('mensaje corto'); }
        u8() { this.need(1); return this.u[this.o++]; }
        i8() { this.need(1); return this.dv.getInt8(this.o++); }
        u16() { this.need(2); const v = this.dv.getUint16(this.o, true); this.o += 2; return v; }
        i16() { this.need(2); const v = this.dv.getInt16(this.o, true); this.o += 2; return v; }
        u32() { this.need(4); const v = this.dv.getUint32(this.o, true); this.o += 4; return v; }
        f32() { this.need(4); const v = this.dv.getFloat32(this.o, true); this.o += 4; return v; }
        cstr() {
            let e = this.o;
            while (e < this.u.length && this.u[e] !== 0) e++;
            const s = utf8.decode(this.u.subarray(this.o, e));
            this.o = Math.min(e + 1, this.u.length);
            return s;
        }
        rest() { const r = this.u.subarray(this.o); this.o = this.u.length; return r; }
    }
    P.Reader = Reader;

    // ---- Estado: [ver][t_ms] + bloques [etapa][len][estado][ind u16][datos] ----
    const BLOCKS = {
        [P.ETAPA.SYS]: ['sys', (r) => ({
            uptime_s: r.u32(), reset_cause: r.u32(), politica: r.u8(), ka_edad_ms: r.u16(), perdidas: r.u16(),
            ult_tipo: r.u8(), ult_t_s: r.u32(), ult_accion: r.u8(), conectado: r.u8(), log_perdidas: r.u16(),
        })],
        [P.ETAPA.ALIM]: ['alim', (r) => ({ vcc: r.u8(), div: r.u8(), riel: r.u8(), vcc_s: r.u32(), riel_s: r.u32() })],
        [P.ETAPA.ACT]: ['act', (r) => ({
            bomba_x10: r.u16(), sello_x10: r.u16(), duty_valv_x10: r.u16(), logica: r.u8(), pol_bomba: r.u8(),
            pol_valv: r.u8(), hz_bomba: r.f32(), hz_valv: r.f32(), vaciado_ms: r.u32(),
        })],
        [P.ETAPA.IO]: ['io', (r) => ({ sw1: r.u8(), sw2: r.u8(), pulsos_sw1: r.u16(), pulsos_sw2: r.u16() })],
        [P.ETAPA.UI]: ['ui', (r) => ({ led: r.u8(), buzzer_hz: r.u16(), buzzer_ms: r.u16() })],
        [P.ETAPA.SEN]: ['sen', (r) => ({
            corriendo: r.u8(), fs: r.u16(), mask: r.u8(), lo_mas: r.u8(), lo_menos: r.u8(), perdidos: r.u16(),
            ecg_mv: r.u16(), pdc_mv: r.u16(), pac_mv: r.u16(), mmhg_x10: r.i16(),
        })],
        [P.ETAPA.I2C]: ['i2c', (r) => ({ bus: r.u8(), encontrados: r.u8(), oled: r.u8(), imu_dir: r.u8() })],
        [P.ETAPA.ECG]: ['ecg', (r) => ({
            activo: r.u8(), fc_lpm: r.u16(), latidos: r.u32(), rr_ms: r.u16(), rechazos: r.u16(), snr_x10: r.u16(),
            amp_uv: r.u32(), flags: r.u8(),
        })],
        [P.ETAPA.SD]: ['sd', (r) => ({
            ocupada: r.u8(), ult_op: r.u8(), ult_etapa: r.u8(), ult_errno: r.i16(), ult_ms: r.u32(),
        })],
    };

    P.decodeStatus = function (u8) {
        const r = new Reader(u8);
        const out = { ver: r.u8(), t_ms: r.u32(), blocks: {}, unknown: [] };
        while (r.left >= 2) {
            const etapa = r.u8();
            const len = r.u8();
            if (len < 3 || r.left < len) break;   // bloque truncado: se ignora el resto
            const body = new Reader(r.u.subarray(r.o, r.o + len));
            r.o += len;
            const estado = body.u8();
            const ind = body.u16();
            const def = BLOCKS[etapa];
            if (def) {
                // Un bloque más largo que lo conocido (firmware más nuevo) se lee igual: lo extra se ignora.
                try { out.blocks[def[0]] = Object.assign({ estado, ind }, def[1](body)); }
                catch (e) { out.unknown.push({ etapa, estado, ind, raw: body.u.subarray(3) }); }
            } else {
                out.unknown.push({ etapa, estado, ind, raw: body.u.subarray(3) });
            }
        }
        return out;
    };

    // ---- Respuesta: [seq][op][rc i8][errno i16][datos] ----
    P.decodeResp = function (u8) {
        const r = new Reader(u8);
        return { seq: r.u8(), op: r.u8(), rc: r.i8(), errno: r.i16(), data: r.rest() };
    };

    P.decodeParamInfo = function (data) {
        const r = new Reader(data);
        const p = {
            idx: r.u16(), id: r.u16(), tipo: r.u8(), grupo: r.u8(), def: r.f32(), min: r.f32(), max: r.f32(),
            nombre: r.cstr(), unidad: r.cstr(), opcionesTxt: r.cstr(),
        };
        p.opciones = p.opcionesTxt ? p.opcionesTxt.split('|') : [];
        return p;
    };

    P.decodeParamValue = function (data) {
        const r = new Reader(data);
        return { id: r.u16(), valor: r.f32() };
    };

    P.decodeSysInfo = function (data) {
        const r = new Reader(data);
        return {
            proto: r.u8(), fw: [r.u8(), r.u8(), r.u8()].join('.'), reset_cause: r.u32(), uptime_ms: r.u32(),
            n_params: r.u16(), build: r.cstr(),
        };
    };

    // ---- Señales (STREAM): [tipo][seq u16][t_ms u32][fs u16][mask][n][u16 x n x canales, intercaladas] ----
    P.decodeStream = function (u8) {
        const r = new Reader(u8);
        const out = { tipo: r.u8(), seq: r.u16(), t_ms: r.u32(), fs: r.u16(), mask: r.u8(), n: r.u8(), ch: {} };
        const keys = [];
        if (out.mask & P.SEN.ECG) keys.push('ecg');
        if (out.mask & P.SEN.PDC) keys.push('pdc');
        if (out.mask & P.SEN.PAC) keys.push('pac');
        if (out.mask & P.SEN.ECGF) keys.push('ecgf');
        if (out.mask & P.SEN.ECGR) keys.push('ecgr');
        for (const k of keys) out.ch[k] = [];
        for (let i = 0; i < out.n; i++) for (const k of keys) out.ch[k].push(r.u16());
        return out;
    };

    // ---- Datos de las respuestas de las fases 2 a 4 ----
    P.decodeSenStart = (d) => { const r = new Reader(d); return { fs: r.u16(), mask: r.u8(), n: r.u8() }; };
    P.decodeF32 = (d) => new Reader(d).f32();
    P.decodeScan = (d) => { const r = new Reader(d); const n = r.u8(); const dirs = []; for (let i = 0; i < n; i++) dirs.push(r.u8()); return { dirs }; };
    P.decodeBatt = (d) => { const r = new Reader(d); return { crudo: r.i16(), config: r.u16(), v_pin: r.f32(), v_pack: r.f32() }; };
    P.decodeRtc = (d) => {
        const r = new Reader(d);
        return {
            seg: r.u8(), min: r.u8(), hora: r.u8(), dia_sem: r.u8(), dia: r.u8(), mes: r.u8(), anio: r.u16(),
            osf: r.u8(), temp_x100: r.i16(), control: r.u8(), status: r.u8(),
        };
    };
    P.LIN = { MEDIR: 0, SOLTAR: 1, RECONECTAR: 2 };
    P.decodeLineas = (d) => {
        const r = new Reader(d);
        return { modo: r.u8(), conectado: r.u8(), sda_alto_pm: r.u16(), scl_alto_pm: r.u16(), sda_cambios: r.u16(),
            scl_cambios: r.u16(), muestras: r.u32(), ms: r.u16() };
    };
    P.decodeImu = (d) => {
        const r = new Reader(d);
        return { dir: r.u8(), who: r.u8(), ax: r.i16(), ay: r.i16(), az: r.i16(), gx: r.i16(), gy: r.i16(), gz: r.i16(), temp: r.i16() };
    };
    // Las respuestas de la SD traen la etapa aunque fallen (los demás campos pueden faltar o venir en 0).
    const tryRead = (d, fn) => { const r = new Reader(d); const o = {}; try { fn(r, o); } catch (e) { /* corto */ } return o; };
    P.decodeSdInfo = (d) => tryRead(d, (r, o) => {
        o.etapa = r.u8(); o.sectores = r.u32(); o.bytes_sector = r.u32(); o.total_mb = r.u32(); o.libre_mb = r.u32();
    });
    P.decodeSdTest = (d) => tryRead(d, (r, o) => {
        o.etapa = r.u8(); o.kb = r.u16(); o.ms_escritura = r.u32(); o.ms_lectura = r.u32(); o.distintos = r.u32(); o.libre_mb = r.u32();
    });
    P.decodeSdBin = (d) => tryRead(d, (r, o) => {
        o.etapa = r.u8(); o.tramas = r.u32(); o.bytes = r.u32(); o.ms = r.u32(); o.nombre = r.cstr();
    });
    P.decodeSdList = (d) => tryRead(d, (r, o) => {
        o.etapa = r.u8();
        const n = r.u8();
        o.archivos = [];
        for (let i = 0; i < n; i++) {
            const b = r.u32();
            const nombre = r.cstr();
            o.archivos.push(b === 0xFFFFFFFF ? { nombre, dir: true } : { nombre, bytes: b, dir: false });
        }
    });
    P.decodeSdEtapa = (d) => tryRead(d, (r, o) => { o.etapa = r.u8(); });

    // ---- Log: [nivel][t_ms][texto] ----
    P.decodeLog = function (u8) {
        const r = new Reader(u8);
        return { nivel: r.u8(), t_ms: r.u32(), texto: utf8.decode(r.rest()) };
    };

    // ---- Órdenes: [seq][op][args] ----
    class Writer {
        constructor() { this.b = []; }
        u8(v) { this.b.push(v & 0xFF); return this; }
        u16(v) { this.b.push(v & 0xFF, (v >> 8) & 0xFF); return this; }
        u32(v) { return this.u16(v & 0xFFFF).u16((v >>> 16) & 0xFFFF); }
        f32(v) {
            const dv = new DataView(new ArrayBuffer(4));
            dv.setFloat32(0, v, true);
            for (let i = 0; i < 4; i++) this.b.push(dv.getUint8(i));
            return this;
        }
        raw(arr) { for (const x of arr) this.b.push(x & 0xFF); return this; }
        cstr(s) { this.raw(new TextEncoder().encode(s)); this.b.push(0); return this; }
        bytes() { return new Uint8Array(this.b); }
    }
    P.Writer = Writer;

    P.cmd = function (seq, op, fill) {
        const w = new Writer().u8(seq).u8(op);
        if (fill) fill(w);
        if (w.b.length > P.CMD_MAX) throw new RangeError('orden demasiado larga');
        return w.bytes();
    };

    // Helpers de las órdenes de esta versión.
    P.args = {
        onoff: (on) => (w) => w.u8(on ? 1 : 0),
        x10: (pct) => (w) => w.u16(Math.max(0, Math.min(1000, Math.round(pct * 10)))),
        valve: (modo, pct) => (w) => w.u8(modo).u16(Math.max(0, Math.min(1000, Math.round(pct * 10)))),
        paramId: (id) => (w) => w.u16(id),
        paramIdx: (idx) => (w) => w.u16(idx),
        paramSet: (id, v) => (w) => w.u16(id).f32(v),
        buzzer: (hz, ms) => (w) => w.u16(Math.round(hz)).u16(Math.round(ms)),
        senStart: (fs, mask) => (w) => w.u16(Math.round(fs)).u8(mask),
        // d: { anio, mes, dia, hora, min, seg, dia_sem (1..7) }
        rtcSet: (d) => (w) => w.u16(d.anio).u8(d.mes).u8(d.dia).u8(d.hora).u8(d.min).u8(d.seg).u8(d.dia_sem),
        // Texto del OLED: ASCII imprimible (el OLED no tiene tildes), '|' = salto de línea.
        oled: (modo, texto) => (w) => {
            w.u8(modo);
            if (texto) w.raw(Array.from(String(texto).normalize('NFD').replace(/[\u0300-\u036f]/g, ''))
                .map((c) => (c.charCodeAt(0) >= 0x20 && c.charCodeAt(0) < 0x7F ? c.charCodeAt(0) : 0x3F)).slice(0, 60));
        },
        u8: (v) => (w) => w.u8(v),
        u16: (v) => (w) => w.u16(v),
        name: (s) => (w) => w.cstr(s),
    };

    // Fecha local del navegador en el formato del DS3231 (día de la semana 1 = lunes ... 7 = domingo).
    P.rtcFromDate = function (dt) {
        return {
            anio: dt.getFullYear(), mes: dt.getMonth() + 1, dia: dt.getDate(), hora: dt.getHours(), min: dt.getMinutes(),
            seg: dt.getSeconds(), dia_sem: ((dt.getDay() + 6) % 7) + 1,
        };
    };

    P.hexToBytes = function (hex) {
        const out = new Uint8Array(hex.length / 2);
        for (let i = 0; i < out.length; i++) out[i] = parseInt(hex.substr(i * 2, 2), 16);
        return out;
    };

    if (typeof module !== 'undefined' && module.exports) module.exports = P;
    else root.BancoProto = P;
})(typeof window !== 'undefined' ? window : globalThis);
