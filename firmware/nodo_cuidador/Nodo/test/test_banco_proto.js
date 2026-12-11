// Protocolo del banco: data_banco/banco_proto.js contra el vector que genera el firmware REAL
// (MCU: make -C tests banco -> test/fixtures/banco_vector.json). Si el formato cambia en un lado y no en el otro,
// esta prueba falla.
const fs = require('fs');
const path = require('path');
const P = require('../data_banco/banco_proto.js');

let fails = 0;
const check = (c, m) => { if (!c) { console.log('  FALLA: ' + m); fails++; } else console.log('  ok: ' + m); };

const vec = JSON.parse(fs.readFileSync(path.join(__dirname, 'fixtures', 'banco_vector.json'), 'utf8'));
const msg = (name) => {
    const m = vec.messages.find((x) => x.name === name);
    if (!m) throw new Error('falta el mensaje ' + name + ' en el vector');
    return { bytes: P.hexToBytes(m.hex), expect: m.expect };
};
const same = (got, exp, what) => {
    for (const k of Object.keys(exp)) {
        const g = got[k];
        const e = exp[k];
        const ok = (typeof e === 'number') ? Math.abs(g - e) < 1e-6 : g === e;
        check(ok, `${what}.${k} = ${JSON.stringify(g)} (esperado ${JSON.stringify(e)})`);
    }
};

check(vec.proto === P.VERSION, 'versión del protocolo igual a la del firmware');

// Estado con los cuatro bloques.
{
    const { bytes, expect } = msg('status');
    const s = P.decodeStatus(bytes);
    check(s.ver === expect.ver && s.t_ms === expect.t_ms, 'estado: versión y hora');
    for (const b of ['sys', 'alim', 'act', 'io', 'ui', 'sen', 'ecg', 'i2c', 'sd']) {
        check(!!s.blocks[b], 'estado: bloque ' + b);
        if (s.blocks[b]) same(s.blocks[b], expect[b], b);
    }
    check(s.unknown.length === 0, 'estado: sin bloques desconocidos');

    // Un bloque de una etapa nueva (firmware más nuevo) no rompe la lectura de los demás.
    const extra = new Uint8Array(bytes.length + 7);
    extra.set(bytes);
    extra.set([0x7F, 5, 2, 0x34, 0x12, 0xAA, 0xBB], bytes.length);
    const s2 = P.decodeStatus(extra);
    check(s2.blocks.io && s2.unknown.length === 1 && s2.unknown[0].etapa === 0x7F && s2.unknown[0].ind === 0x1234,
        'estado: una etapa desconocida se informa aparte, sin romper las conocidas');
}

// Respuestas.
{
    const { bytes, expect } = msg('resp_param_set');
    const r = P.decodeResp(bytes);
    same(r, { seq: expect.seq, op: expect.op, rc: expect.rc, errno: expect.errno }, 'resp_param_set');
    same(P.decodeParamValue(r.data), { id: expect.id, valor: expect.valor }, 'resp_param_set.valor');
}
{
    const { bytes, expect } = msg('resp_error');
    const r = P.decodeResp(bytes);
    same(r, expect, 'resp_error');
    check(P.RC_TXT[r.rc] === 'orden no implementada en este firmware', 'texto del código de error');
}
{
    const { bytes, expect } = msg('resp_param_info');
    const r = P.decodeResp(bytes);
    const p = P.decodeParamInfo(r.data);
    same(p, { idx: expect.idx, id: expect.id, tipo: expect.tipo, grupo: expect.grupo, def: expect.def,
        min: expect.min, max: expect.max, nombre: expect.nombre, unidad: expect.unidad }, 'param_info');
    check(p.opcionesTxt === expect.opciones && p.opciones.length === 2, 'param_info: opciones del enumerado');
}

// Log con UTF-8.
{
    const { bytes, expect } = msg('log');
    same(P.decodeLog(bytes), expect, 'log');
}

// Órdenes: el navegador arma exactamente los bytes que espera el firmware.
{
    const { bytes, expect } = msg('cmd_valve');
    const b = P.cmd(expect.seq, expect.op, P.args.valve(expect.modo, expect.x10 / 10));
    check(Buffer.from(b).equals(Buffer.from(bytes)), 'orden de válvula idéntica a la del firmware');
}
{
    const { bytes, expect } = msg('cmd_param_set');
    const b = P.cmd(expect.seq, expect.op, P.args.paramSet(expect.id, expect.valor));
    check(Buffer.from(b).equals(Buffer.from(bytes)), 'orden PARAM_SET idéntica a la del firmware');
}

// Fases 2 a 4: señales, RTC, batería, IMU, escaneo, SD y órdenes nuevas.
{
    const { bytes, expect } = msg('stream');
    const st = P.decodeStream(bytes);
    same(st, { tipo: expect.tipo, seq: expect.seq, t_ms: expect.t_ms, fs: expect.fs, mask: expect.mask, n: expect.n }, 'stream');
    check(JSON.stringify(st.ch.ecg) === JSON.stringify(expect.ecg) && JSON.stringify(st.ch.pac) === JSON.stringify(expect.pac)
        && st.ch.pdc === undefined, 'stream: muestras intercaladas por canal');
    check(Math.abs(P.codeToMv(16383) - 3599.78) < 0.01, 'código del SAADC a mV');
    const e = msg('stream_ecg');
    const s2 = P.decodeStream(e.bytes);
    check(s2.mask === e.expect.mask && JSON.stringify(s2.ch.ecg) === JSON.stringify(e.expect.ecg)
        && JSON.stringify(s2.ch.ecgf) === JSON.stringify(e.expect.ecgf) && JSON.stringify(s2.ch.ecgr) === JSON.stringify(e.expect.ecgr),
        'stream con ECG filtrado y marcas R');
}
{
    const { bytes, expect } = msg('resp_rtc');
    const r = P.decodeResp(bytes);
    const { seq, op, ...campos } = expect;
    same(r, { seq, op, rc: 0 }, 'resp_rtc');
    same(P.decodeRtc(r.data), campos, 'rtc');
}
{
    const { bytes, expect } = msg('resp_batt');
    const r = P.decodeResp(bytes);
    same(P.decodeBatt(r.data), { crudo: expect.crudo, config: expect.config, v_pin: expect.v_pin, v_pack: expect.v_pack }, 'batt');
}
{
    const { bytes, expect } = msg('resp_imu');
    const { seq, op, ...campos } = expect;
    same(P.decodeImu(P.decodeResp(bytes).data), campos, 'imu');
}
{
    const { bytes, expect } = msg('resp_scan');
    check(JSON.stringify(P.decodeScan(P.decodeResp(bytes).data).dirs) === JSON.stringify(expect.dirs), 'escaneo I2C');
}
{
    const { bytes, expect } = msg('resp_sd_test');
    const r = P.decodeResp(bytes);
    same(r, { seq: expect.seq, op: expect.op, rc: expect.rc, errno: expect.errno }, 'resp_sd_test');
    same(P.decodeSdTest(r.data), { etapa: expect.etapa, kb: expect.kb, ms_escritura: expect.ms_escritura,
        ms_lectura: expect.ms_lectura, distintos: expect.distintos, libre_mb: expect.libre_mb }, 'sd_test');
    check(P.SD_ETAPA_TXT[expect.etapa] === 'comparación', 'texto de la etapa de la SD');
}
{
    const { bytes, expect } = msg('resp_sd_list');
    const l = P.decodeSdList(P.decodeResp(bytes).data);
    check(l.etapa === expect.etapa && JSON.stringify(l.archivos) === JSON.stringify(expect.archivos), 'lista de la SD');
}
{
    const { bytes, expect } = msg('resp_sd_bin');
    const { seq, op, ...campos } = expect;
    same(P.decodeSdBin(P.decodeResp(bytes).data), campos, 'sd_bin');
}
{
    const { bytes, expect } = msg('resp_sd_info');
    const { seq, op, ...campos } = expect;
    same(P.decodeSdInfo(P.decodeResp(bytes).data), campos, 'sd_info');
    check(P.decodeSdTest(new Uint8Array([6])).etapa === 6, 'una respuesta de SD corta (solo la etapa) se lee igual');
}
const cmdIgual = (name, bytes) => {
    const m = msg(name);
    check(Buffer.from(bytes).equals(Buffer.from(m.bytes)), `orden ${name} idéntica a la del firmware`);
    return m.expect;
};
{
    const e = msg('cmd_buzzer').expect;
    cmdIgual('cmd_buzzer', P.cmd(e.seq, e.op, P.args.buzzer(e.hz, e.ms)));
}
{
    const e = msg('cmd_sen_start').expect;
    cmdIgual('cmd_sen_start', P.cmd(e.seq, e.op, P.args.senStart(e.fs, e.mask)));
}
{
    const e = msg('cmd_rtc_set').expect;
    cmdIgual('cmd_rtc_set', P.cmd(e.seq, e.op, P.args.rtcSet(e)));
    const d = P.rtcFromDate(new Date(e.anio, e.mes - 1, e.dia, e.hora, e.min, e.seg));
    check(d.dia_sem === e.dia_sem && d.mes === e.mes && d.anio === e.anio, 'fecha del navegador al formato del DS3231 (lunes = 1)');
}
{
    const e = msg('cmd_oled').expect;
    cmdIgual('cmd_oled', P.cmd(e.seq, e.op, P.args.oled(e.modo, e.texto)));
    const b = P.cmd(1, P.OP.OLED, P.args.oled(3, 'Señal ñ'));
    check(Buffer.from(b.slice(3)).toString('latin1') === 'Senal n', 'OLED: las tildes se quitan (el OLED solo tiene ASCII)');
}
{
    const e = msg('cmd_sd_borrar').expect;
    cmdIgual('cmd_sd_borrar', P.cmd(e.seq, e.op, P.args.name(e.nombre)));
}

{
    const e = msg('cmd_i2c_lineas').expect;
    cmdIgual('cmd_i2c_lineas', P.cmd(e.seq, e.op, P.args.u8(e.modo)));
    const { bytes, expect } = msg('resp_i2c_lineas');
    const { seq, op, ...campos } = expect;
    const r = P.decodeResp(bytes);
    check(r.seq === seq && r.op === op && r.op === P.OP.I2C_LINEAS, 'resp_i2c_lineas: cabecera');
    same(P.decodeLineas(r.data), campos, 'i2c_lineas');
}

check(P.resetCauseText(0x11) === 'pin de reset (SW3), watchdog', 'texto de la causa del reinicio');

if (fails) {
    console.log(`test_banco_proto: ${fails} FALLAS`);
    process.exit(1);
}
console.log('test_banco_proto: OK');
