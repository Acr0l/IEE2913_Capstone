// Dashboard del banco (data_banco/index.html + banco.js REALES) en jsdom, contra el Holter simulado (banco_sim.js).
// Además comprueba que la tabla de parámetros del simulador es idéntica a la del firmware (vector del MCU).
const { JSDOM } = require(require.resolve('jsdom', { paths: [__dirname, process.cwd()] }));
const fs = require('fs');
const path = require('path');
const { TextEncoder, TextDecoder } = require('util');
const DATA = path.resolve(__dirname, '../data_banco');

let fails = 0;
const check = (c, m) => { if (!c) { console.log('  FALLA: ' + m); fails++; } else console.log('  ok: ' + m); };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function until(fn, ms = 4000, step = 50) {
    const t0 = Date.now();
    while (Date.now() - t0 < ms) { if (fn()) return true; await sleep(step); }
    return fn();
}

(async () => {
    const html = fs.readFileSync(path.join(DATA, 'index.html'), 'utf8');
    const dom = new JSDOM(html, { runScripts: 'outside-only', pretendToBeVisual: true, url: 'http://192.168.4.1/?sim=1' });
    const w = dom.window;
    w.TextEncoder = TextEncoder;
    w.TextDecoder = TextDecoder;
    const $ = (id) => w.document.getElementById(id);
    const run = (f) => w.eval(fs.readFileSync(path.join(DATA, f), 'utf8'));

    run('banco_proto.js');
    run('banco_sim.js');

    // Tabla del simulador == tabla del firmware.
    const vec = JSON.parse(fs.readFileSync(path.join(__dirname, 'fixtures', 'banco_vector.json'), 'utf8'));
    const sim = w.BancoSim.PARAMS.map((p) => ({ id: p.id, tipo: p.tipo, grupo: p.grupo, def: p.def, min: p.min, max: p.max, nombre: p.nombre, unidad: p.unidad, opciones: p.opc }));
    check(JSON.stringify(sim) === JSON.stringify(vec.params), 'la tabla de parámetros del simulador es la del firmware');

    // Capturar el socket simulado y "cargar" banco_sim.js cuando banco.js lo pide.
    const Orig = w.BancoSim.FakeSocket;
    let sock = null;
    w.BancoSim.FakeSocket = class extends Orig { constructor() { super(); sock = this; } };
    const append = w.document.head.appendChild.bind(w.document.head);
    w.document.head.appendChild = (el) => {
        if (el.tagName === 'SCRIPT' && /banco_sim\.js$/.test(el.src)) { setTimeout(() => el.onload(), 0); return el; }
        return append(el);
    };
    run('banco.js');

    // ---- Conexión y lectura de parámetros ----
    check(await until(() => /SIMULADO/.test($('b-nodo').textContent)), 'insignia del Nodo (simulado)');
    check(await until(() => /enlazado/.test($('b-holter').textContent)), 'insignia del Holter enlazado');
    check(await until(() => w.document.querySelectorAll('.params .pc').length === vec.params.length, 6000), `los ${vec.params.length} parámetros se arman desde el Holter`);
    check(w.document.querySelectorAll('.params[data-grupo="3"] .pc').length === 3, 'los de sensores van en la tarjeta de señales');
    check(/NIBP_CAL_ZERO_MV\s+80\b/.test($('p-cfg').value) && /NIBP_CAL_SPAN_MV\s+\(NIBP_CAL_ZERO_MV \+ 270\)/.test($('p-cfg').value) &&
          /BATTERY_DIVIDER_RATIO\s+3f/.test($('p-cfg').value), 'bloque para app_config.h con la recta de presión (80 mV, +270 mV a 190 mmHg) y el divisor');
    check(w.document.querySelectorAll('.params[data-grupo="2"] .pc').length === 6, 'los de actuadores van en la tarjeta de actuadores');
    check(/banco SIMULADO/.test($('sys-fw').textContent), 'firmware del Holter mostrado');
    check(/NIBP_PUMP_PWM_HZ\s+100/.test($('p-cfg').value), 'bloque para app_config.h con la frecuencia de producción');

    // ---- Dominios ----
    check(await until(() => $('sw-vcc').textContent === 'Apagado'), 'VCC apagado al arrancar');
    $('sw-vcc').click();
    check(await until(() => $('sw-vcc').textContent === 'Encendido'), 'VCC se enciende desde el dashboard');
    $('sw-div').click();
    check(await until(() => $('sw-div').textContent === 'Encendido'), 'divisor de batería encendido');

    // ---- Actuadores: bomba sin riel (permitido, solo se marca) ----
    $('pump-num').value = '55';
    $('pump-num').dispatchEvent(new w.Event('change'));
    check(await until(() => $('pump-now').textContent === '55.0 %'), 'bomba a 55 % (el estado del Holter lo confirma)');
    check(await until(() => /riel apagado/.test($('act-ind').textContent)), 'indicador: duty con el riel apagado, sin bloquear');

    // ---- Lógica de la válvula NC: 0 % sellado = duty eléctrico 100 % ----
    const sel = [...w.document.querySelectorAll('.params[data-grupo="2"] select')].find((s) => /Lógica/.test(s.getAttribute('aria-label')));
    sel.value = '1';
    sel.dispatchEvent(new w.Event('change'));
    check(await until(() => $('valve-duty').textContent === '100.0 %' && $('valve-seal').textContent === '0.0 %'), 'válvula NC: abierta = duty 100 %');
    check(await until(() => /NIBP_VALVE_ENERGIZED_SEALS\s+0/.test($('p-cfg').value)), 'el bloque de producción avisa que NC exige cambiar código');

    // Válvula sellada al 80 % en modo % sellado.
    $('valve-num').value = '80';
    $('valve-num').dispatchEvent(new w.Event('change'));
    check(await until(() => $('valve-seal').textContent === '80.0 %' && $('valve-duty').textContent === '20.0 %'), 'válvula NC al 80 % sellado = duty 20 %');

    // ---- PARO con válvula NC y riel encendido: vacía y después corta el riel ----
    const vent = [...w.document.querySelectorAll('.params[data-grupo="2"] input')].find((i) => /Válvula abierta antes/.test(i.getAttribute('aria-label')));
    vent.value = '600';
    vent.dispatchEvent(new w.Event('change'));
    $('sw-rail').click();
    check(await until(() => $('sw-rail').textContent === 'Encendido'), 'riel encendido');
    $('paro').click();
    check(await until(() => /vaciando/.test($('act-ind').textContent)), 'PARO con NC: vaciando con el riel encendido');
    check(await until(() => $('pump-now').textContent === '0.0 %'), 'PARO: bomba a 0');
    check(await until(() => $('sw-rail').textContent === 'Apagado', 3000), 'PARO: el riel se corta tras el vaciado');

    // ---- Pérdida del keepalive: política por defecto «apagar y vaciar» ----
    sel.value = '0';   // vuelta a NA: apagar corta el riel de inmediato
    sel.dispatchEvent(new w.Event('change'));
    const ka = [...w.document.querySelectorAll('.params[data-grupo="1"] input')].find((i) => /keepalive/.test(i.getAttribute('aria-label')));
    ka.value = '600';
    ka.dispatchEvent(new w.Event('change'));
    $('sw-rail').click();
    $('pump-num').value = '40';
    $('pump-num').dispatchEvent(new w.Event('change'));
    check(await until(() => $('pump-now').textContent === '40.0 %' && $('sw-rail').textContent === 'Encendido'), 'bomba al 40 % con el riel encendido');
    const realSend = sock.send.bind(sock);
    sock.send = (d) => { if (d !== 'k') realSend(d); };   // el dashboard "deja de mandar keepalive"
    check(await until(() => $('pump-now').textContent === '0.0 %' && $('sw-rail').textContent === 'Apagado', 4000), 'sin keepalive: se aplica «apagar y vaciar»');
    check(await until(() => /sin keepalive/.test($('sys-last').textContent) && /apagar y vaciar/.test($('sys-last').textContent)), 'la pérdida queda registrada con la acción aplicada');
    sock.send = realSend;

    // ---- Parámetro numérico y bloque para producción ----
    const hz = [...w.document.querySelectorAll('.params[data-grupo="2"] input')].find((i) => /Frecuencia PWM de la bomba/.test(i.getAttribute('aria-label')));
    hz.value = '20000';
    hz.dispatchEvent(new w.Event('change'));
    check(await until(() => /NIBP_PUMP_PWM_HZ\s+20000.*distinto de producción/.test($('p-cfg').value)), 'frecuencia de la bomba 20 kHz y marcada como distinta');
    check(await until(() => /bomba 20000 Hz/.test($('valve-cfg').textContent)), 'el estado del Holter informa la frecuencia nueva');
    check(hz.parentElement.classList.contains('changed'), 'el parámetro cambiado se resalta');

    // ---- Valores de producción ----
    $('p-defaults').click();
    check(await until(() => /NIBP_PUMP_PWM_HZ\s+100$/m.test($('p-cfg').value)), 'valores de producción restaurados');

    // ---- Botones de la placa ----
    sock.pressButton(1, true);
    check(await until(() => $('sw1-dot').classList.contains('on') && $('sw1-n').textContent === '1'), 'SW1 presionado y contado');
    sock.pressButton(1, false);
    check(await until(() => !$('sw1-dot').classList.contains('on')), 'SW1 suelto');

    // ---- Interfaz: LED rojo y buzzer ----
    $('sw-led').click();
    check(await until(() => $('sw-led').textContent === 'Encendido'), 'LED rojo encendido');
    $('bz-hz').value = '2400';
    $('bz-ms').value = '0';
    $('bz-on').click();
    check(await until(() => /2400 Hz \(continuo\)/.test($('bz-now').textContent)), 'buzzer a 2400 Hz continuo');
    $('paro').click();
    check(await until(() => $('bz-now').textContent === 'en silencio'), 'PARO silencia el buzzer');

    // ---- Bus I2C (VCC ya encendido) ----
    $('i2c-scan').click();
    check(await until(() => /0x3C OLED/.test($('i2c-found').textContent) && /0x6A IMU/.test($('i2c-found').textContent)), 'escaneo: OLED, ADS, RTC e IMU encontrados');
    check(!/falta/.test($('i2c-found').textContent), 'escaneo: no falta ninguno de los esperados');
    $('batt-read').click();
    check(await until(() => /pack 8\.200 V/.test($('batt-out').textContent)), 'batería: pack 8,2 V con el divisor encendido');
    $('rtc-read').click();
    check(await until(() => /OSF = 1/.test($('rtc-out').textContent)), 'RTC con OSF sin programar');
    $('rtc-set').click();
    const okRtc = await until(() => /OSF = 0/.test($('rtc-out').textContent) && /diferencia con este equipo: [+-]?[0-2] s/.test($('rtc-out').textContent));
    check(okRtc, 'RTC programado con la hora del equipo' + (okRtc ? '' : ` (${$('rtc-out').textContent})`));
    $('imu-read').click();
    check(await until(() => /WHO_AM_I 0x69 \(LSM6DS3\)/.test($('imu-out').textContent) && /\|a\| 1\.00/.test($('imu-out').textContent)), 'IMU: WHO_AM_I y aceleración ~1 g');
    $('lin-soltar').click();
    check(await until(() => /pines SUELTOS · SDA 100\.0 % alto, 0 cambios/.test($('lin-out').textContent)), 'líneas I2C: soltar y medir');
    $('lin-reconectar').click();
    check(await until(() => /pines en el TWIM/.test($('lin-out').textContent)), 'líneas I2C: reconectar');
    $('oled-txt').value = 'Hola|banco';
    $('oled-show').click();
    check(await until(() => /OLED encendido/.test($('i2c-ind').textContent)), 'OLED encendido con texto');

    // ---- microSD ----
    $('sd-info').click();
    check(await until(() => /3862528 sectores de 512 B/.test($('sd-out').textContent)), 'SD: información de la tarjeta');
    $('sd-kb').value = '64';
    $('sd-test').click();
    check(await until(() => /^OK · escritura/.test($('sd-out').textContent) && /0 bytes distintos/.test($('sd-out').textContent)), 'SD: prueba de 64 KiB sin diferencias');
    $('sd-secs').value = '5';
    $('sd-bin').click();
    check(await until(() => /BANCO01\.BIN: \d+ tramas/.test($('sd-out').textContent), 6000), 'SD: .BIN real grabado');
    check(await until(() => /BANCO01\.BIN/.test($('sd-files').textContent)), 'SD: el .BIN aparece en la lista');
    const del = [...$('sd-files').querySelectorAll('button')].find((b) => /BANCO01/.test(b.closest('tr').textContent));
    del.click();
    check(await until(() => !/BANCO01\.BIN/.test($('sd-files').textContent) && /BANCO\.TST/.test($('sd-files').textContent)), 'SD: borrar un archivo de prueba');
    check(!$('sd-files').querySelector('tr:first-child button'), 'SD: las carpetas del sistema no se pueden borrar');

    // ---- Señales ----
    $('sen-start').click();
    check(await until(() => /250 Hz: ECG, presión DC, presión AC/.test($('sen-ind').textContent)), 'señales a 250 Hz con los tres canales');
    check(await until(() => /mmHg/.test($('sen-mmhg').textContent)), 'presión en mmHg en el estado');
    await sleep(600);
    let csv = null;
    w.URL.createObjectURL = (blob) => { csv = blob; return 'blob:x'; };
    w.URL.revokeObjectURL = () => {};
    $('sen-csv').click();
    const txt = csv ? await csv.text() : '';
    const filas = txt.trim().split('\n');
    check(/^t_s,ecg_mV,pdc_mV,pdc_mmHg,pac_mV,ecg_filtrado_mV,marca_R$/.test(filas[0]) && filas.length > 100, `CSV con ${filas.length - 1} muestras de los tres canales y el ECG filtrado`);
    check(/250 Hz: ECG, presión DC, presión AC, ECG filtrado, marcas R/.test($('sen-ind').textContent), 'con ECG a 250 Hz se piden también los canales del análisis');
    $('prs-cero').click();
    check(await until(() => /Cero de presión = \d+\.\d mV/.test($('log').textContent)), 'cero de presión tomado de la media DC');
    $('sen-stop').click();
    check(await until(() => $('sen-est').textContent === 'apagada'), 'señales detenidas');

    // ---- ECG ----
    $('ecg-start').click();
    check(await until(() => /aprendiendo/.test($('ecg-ind').textContent)), 'ECG: arranca aprendiendo');
    check(await until(() => $('ecg-fc').textContent === '72 lpm', 8000), 'ECG: FC del análisis');
    check(/^\d+$/.test($('ecg-lat').textContent) && Number($('ecg-lat').textContent) >= 4, 'ECG: latidos contados');
    check($('ecg-rr').textContent === '833 ms' && $('ecg-snr').textContent === '15.2' && $('ecg-amp').textContent === '715 mV', 'ECG: R-R, QRS/ruido y amplitud');
    $('ecg-stop').click();
    check(await until(() => /detenido/.test($('ecg-ind').textContent)), 'ECG: detenido');

    // ---- Consola ----
    check(/Holter BANCO \(simulado\) listo/.test($('log').textContent), 'el log del Holter llega a la consola');
    check(/→ PARO/.test($('log').textContent) && /← PARO: OK/.test($('log').textContent), 'la consola registra la orden y su respuesta');

    // ---- Sin estado: tarjetas marcadas como viejas ----
    sock.close();
    check(await until(() => $('c-act').classList.contains('stale'), 5000), 'sin estado del Holter las tarjetas se marcan como viejas');

    dom.window.close();
    if (fails) { console.log(`test_banco_dashboard: ${fails} FALLAS`); process.exit(1); }
    console.log('test_banco_dashboard: OK');
    process.exit(0);
})().catch((e) => { console.error(e); process.exit(1); });
