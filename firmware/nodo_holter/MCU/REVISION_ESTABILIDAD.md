# Revisión de estabilidad: reinicios, telemetría, BLE y dashboard (27-10-2026)

Alcance: firmware del Holter (`MCU/`, NCS 3.4.1), firmware del Nodo (`Nodo/src`) y dashboard (`Nodo/data`). Firmware
de la versión **2.2.0** (`HOLTER_FW_MINOR` 1 → 2). Holter y Nodo se actualizan juntos, aunque el protocolo sigue siendo
compatible en ambos sentidos: el Nodo nuevo acepta un Holter viejo y al revés.

## Resumen

| # | Hallazgo | Riesgo | Qué se hizo |
|---|---|---|---|
| 1 | Carrera con `default_conn` en `ble_gatt.c`: si el enlace se cortaba entre dos lecturas, `bt_gatt_is_subscribed(NULL)` hacía saltar un `__ASSERT` y, con `CONFIG_ASSERT=y` + reinicio ante errores fatales, el Holter **se reiniciaba**. Es más probable a distancia, donde los cortes son frecuentes. | **Alto**: reinicio con sesión en curso | Referencias a la conexión tomadas bajo spinlock (`conn_get()`), en todas las rutas |
| 2 | Driver SPI de la microSD de Zephyr (`sdhc_spi_wait_unbusy`, llamado con `interval_ticks = 0`): si la tarjeta queda "ocupada", espera **sin plazo**, porque el contador de tiempo nunca baja. Basta un cable o un contacto flojo en la SD: el hilo SD se cuelga, vence su checkpoint y el WDT reinicia el Holter con la sesión en curso. | **Alto** | Con sesión: **no se reinicia**. Se levanta la alarma 0x17 y el bit de error de SD, y el ECG, la presión y el BLE siguen. En Reposo sí se reinicia, 15 s después de la parada, para recuperar la SD |
| 3 | Montaje y apertura de la SD (init, `fs_mount`, `fs_statvfs`: en FAT32 puede recorrer toda la FAT) sin latido del watchdog, con el checkpoint ya exigido porque el estado pasa a adquisición antes de abrir. Con una tarjeta grande o lenta: reinicio al iniciar. | Medio | Plazo de 20 s para las operaciones lentas conocidas (`watchdog_checkpoint_grace`) |
| 4 | SAADC que deja de entregar buffers: reinicio directo por WDT a los 3 s | Medio | Auto-recuperación: tras 1 s sin buffers se reinicia el muestreo. Si no vuelve, actúa el WDT igual que antes |
| 5 | No había forma de saber **por qué** se reinició el Holter | — | Causa del reinicio (ver abajo) en Slow_Telemetry[34-35], en el dashboard y en la SD |
| 6 | Fast_Telemetry podía quedar **bloqueada sin plazo** dentro de la pila BLE (fuera de la workqueue del sistema, `bt_gatt_notify` espera un buffer con `K_FOREVER`). Corría además con prioridad 6, sobre la sesión y la SD | Medio | No espera nunca: a lo sumo 2 paquetes sin confirmar; si hay más, se descarta y el contador marca el hueco. Prioridad 9 (baja) |
| 7 | Potencias de TX por defecto: Holter 0 dBm, Nodo +3 dBm | Alcance | Holter **+8 dBm**, Nodo **+9 dBm** (escaneo, conexiones y anuncio) |
| 8 | Dashboard: cada 4 s releía la sesión **entera** desde IndexedDB y, siguiendo el ECG, refiltraba 15 min de señal. Con 24 h: ~65 ms cada 4 s en un PC (4-5x más en un teléfono) y ~230 ms por cada recarga del ECG, creciendo con la duración | **Alto** para el uso real | Lectura incremental, filtros y detector sin asignaciones por muestra, margen del ECG acotado. Queda **plano**: ~10-50 ms con 24 o 72 h |
| 9 | Con el almacenamiento del navegador lleno, la copia se detenía en silencio ("copiando" para siempre) | Medio | Mensaje explícito y reintento solo; el error se borra al volver el espacio |

## 1. ¿Cable o watchdog? La causa del reinicio

El Holter ahora informa la causa del reinicio que precedió al arranque actual:

| Slow_Telemetry[34] | Significa | Slow_Telemetry[35] (detalle) |
|---|---|---|
| 1 `POWER` | **Corte de alimentación o caída de tensión** (RESETREAS vacío): cable, conector, batería, interruptor | — |
| 2 `PIN` | Pin/botón RESET | — |
| 3 `WATCHDOG` | El WDT reinició | Checkpoint sin latido: bit0 ECG, bit1 presión, bit2 SD (0 = el supervisor ni alcanzó a correr) |
| 4 `FATAL` | Error fatal del firmware | `(razón << 3) \| hilo`. Razón: 0 hard fault, 2 **desborde de pila**, 3 oops, 4 **assert**. Hilo: 1 ECG, 2 presión, 3 SD, 4 envío BLE, 5 pila BLE/sistema, 6 otro |
| 5 `LOCKUP` | Bloqueo de la CPU | — |
| 6 `SOFTWARE` | Reinicio pedido por software | — |

Cómo se obtiene (`reset_diag.c`):
- **RESETREAS** del nRF52840. El bootloader UF2 de Adafruit no lo borra (lo indica su `main.c`), así que llega intacto
  a la aplicación. Si está vacío, el reinicio fue por encendido o por brown-out: el MCU se quedó sin alimentación.
- **GPREGRET2**, un registro retenido: el supervisor del watchdog anota qué checkpoint venció antes de dejar expirar el
  WDT, y el manejador de errores fatales anota la razón y el hilo. Como respaldo, la marca del watchdog también se guarda
  en NVS (id 9), por si un reinicio por WDT no conserva el registro. El manejador propio reemplaza al de NCS
  (`CONFIG_RESET_ON_FATAL_ERROR=n`) y sigue reiniciando igual que antes.

En el dashboard, el aviso «El Holter se reinició y detuvo el monitoreo» ahora agrega la causa, por ejemplo «Causa: corte
de alimentación (revisar cable, conector y batería)» o «Causa: watchdog: SD sin actividad». En la SD, el evento
«sesión anterior interrumpida» lleva la causa en `v[0..1]`, y `read_holter.py --events` la muestra.

**Procedimiento para cerrar la duda** (con el equipo real):
1. Flashear Holter 2.2.0 y el Nodo nuevo, y subir el sistema de archivos del Nodo (`pio run -t uploadfs`).
2. Usar el equipo como hasta ahora. Ante cada reinicio, anotar la causa que muestra el dashboard.
3. Si dice **corte de alimentación**: es hardware. Para confirmarlo, mover el cable o el conector a propósito y ver que
   se repita con la misma causa.
4. Si dice **watchdog** o **error fatal**: es firmware, y el detalle dice qué hilo y por qué. Con `diag.conf` se puede
   capturar el log serie del momento.

## 2. Telemetría de baja prioridad (en especial lo que va al Nodo)

- **Fast_Telemetry** (ECG en vivo): hilo con prioridad 9, por debajo de la adquisición, la NIBP, la sesión y la SD. Nunca
  espera buffers de la pila BLE. Admite 2 notificaciones sin confirmar; si hay más, el paquete se descarta y el contador
  `ecg_seq` hace que el Nodo corte la traza en ese punto. Un enlace saturado ya no puede dejar un hilo bloqueado dentro
  de la pila BLE.
- **Slow_Telemetry y Alarms**: salen de la workqueue del sistema, donde Zephyr no espera buffers (`-ENOMEM`). Las alarmas
  se reintentan; la telemetría lenta sale de nuevo al segundo siguiente. Un `-ENOMEM` ya no llena el log.
- **Histórico de la SD**: sin cambios. Ya era el hilo de menor prioridad, con a lo sumo 2 notificaciones en vuelo.
- Presupuesto de buffers ATT: 2 (Fast) + 2 (histórico) + Slow/Alarms (no esperan) < 8. La aplicación ya no puede agotarlos.
- Todos los usos de la conexión toman una referencia propia, así que un corte del enlace en mitad de una notificación ya
  no puede reiniciar el equipo (hallazgo 1).

## 3. BLE: estabilidad y alcance

Lo que ya estaba bien: intervalo de 30-50 ms con supervision timeout de 4 s; MTU 247 + DLE; coexistencia con prioridad
BT; AP WiFi a 11 dBm y HT20; reconexión por MAC guardada; anuncio rápido en `recycled`.

Cambios:
- **Potencia de transmisión**: Holter a +8 dBm (`CONFIG_BT_CTLR_TX_PWR_PLUS_8`, máximo del nRF52840). El Nodo a +9 dBm
  (`NimBLEDevice::setPower`, también en el handle de cada conexión). Son unos 8 dB más de margen en el sentido
  Holter → Nodo y 6 dB en el otro. En espacio libre eso equivale a unas 2 a 2,5 veces la distancia. El costo es de unos
  mA mientras transmite el radio, solo una fracción pequeña de cada intervalo.
- **Reconexión** más rápida tras un corte: espera de 1 / 2 / 5 s entre intentos (antes 2 / 5 / 10 s).
- **Medición del enlace** para la prueba de distancia: el Nodo lee el RSSI cada 2 s y cuenta las caídas del enlace. El
  indicador de conexión dice «señal buena / regular / débil». El texto emergente muestra los dBm y las caídas, y el JSON
  trae `rssi` y `link_drops`.

Prueba de distancia sugerida: con una sesión en curso, alejarse por etapas (por ejemplo, de 5 m en 5 m, con y sin
paredes, y con el Holter puesto sobre el cuerpo). En cada punto, esperar 1 min y anotar el RSSI, si el ECG en vivo tiene
cortes y si `link_drops` subió. El alcance útil llega hasta donde la señal pasa a «débil» (< −85 dBm).

Límites físicos que el firmware no cambia:
- El ESP32-WROOM-32 es BLE 4.2: no tiene PHY Coded (Long Range). Para más alcance hace falta otro hardware en el Nodo,
  por ejemplo un ESP32-C3/S3 con PHY Coded.
- La antena del SuperMini nRF52840 es pequeña y el cuerpo atenúa la señal. La orientación y la posición del Holter
  importan más que cualquier ajuste.

## 4. Dashboard con mucha información

Prueba de carga nueva: `node test/test_stress_registro.js <horas>`. Crea una sesión sintética con el formato real
(24 h ≈ 88 000 tramas = 45 MB, un ciclo de presión cada 30 min y eventos), la copia con el motor real y mide el hilo
principal del navegador:

| Medición (en un PC) | Antes, 24 h | Después, 24 h | Después, 72 h |
|---|---|---|---|
| Redibujo periódico del registro (cada 4 s) | 61-66 ms, crece con la duración | 9-22 ms | 30-52 ms |
| Recarga del ECG de 5 min siguiendo lo último (con cada ECG nuevo) | 228 ms | 73 ms | 97 ms |
| Guardar y procesar lo que llega (cada 0,5 s) | p99 7 ms | p99 7 ms | p99 4 ms |
| Primera carga de la sesión (una sola vez, al abrir) | 465 ms | 458 ms | 1,3 s |

En un teléfono, estos tiempos son unas 4-5 veces mayores. Antes, el redibujo de 24 h ya costaba ~0,3 s de cada 4 s y
la vista del ECG ~1 s por recarga; ahora queda bajo ~0,1-0,25 s.

Cambios: lectura incremental de IndexedDB (`Store.getAllFrom`: en cada refresco se lee solo lo nuevo). `filtfilt` y el
detector de QRS trabajan sin asignaciones por muestra; se verificó que dan resultados **idénticos** a los anteriores.
El margen del ECG queda acotado a 60 s. La caché de ciclos tiene una entrada por ciclo (antes acumulaba una por cada
largo intermedio). Hay un mensaje claro si el almacenamiento del navegador se llena, y se pide almacenamiento
persistente donde el navegador lo permite (en http desde el Nodo normalmente no lo permite: el navegador podría borrar
registros viejos si le falta espacio, aunque la SD del Holter conserva todo).

El monitor en vivo ya era acotado (buffer de 1 250 muestras, una lista de alarmas) y no cambió.

## 5. Lo que se revisó y quedó como estaba

- WDT de 2 s con supervisor de prioridad 10, alimentado cada 500 ms. Los checkpoints de ECG (en adquisición) y NIBP
  (siempre) siguen reiniciando: un ECG o un control de presión colgado sí justifican el reinicio, y al reiniciar la
  manga se ventila sola.
- Secciones críticas con `g_telemetry_mutex`: todas cortas, ninguna llama algo bloqueante adentro.
- Productores hacia la SD y desde ISR: todos sin espera (`K_NO_WAIT`); la ISR del SAADC tiene esperas acotadas (≤ 1 ms).
- La guarda MPU de pila (`CONFIG_HW_STACK_PROTECTION`) ya estaba activa. Un desborde de pila ahora queda identificado
  como causa (razón 2). Se agrandaron las pilas del histórico BLE (1 024 → 1 536 B) y del supervisor (768 → 1 536 B,
  porque ahora escribe la marca en NVS). Conviene mirar las líneas `K` de `diag.conf` en una sesión larga para confirmar
  el margen de cada hilo.
- Nodo: tareas sin esperas largas en los callbacks de NimBLE, colas acotadas y WebSocket con control de cola. Sin cambios.

## 6. Verificación

- Firmware del Holter compilado con **NCS v3.4.1** y Zephyr SDK 1.0.1 en las tres configuraciones: Pro Micro UF2
  (RAM 46,6 %, flash 42 %), Pro Micro + `diag.conf` y nRF52840 DK. Sin advertencias propias; la única del build de la DK
  viene del driver USB de NCS.
- Nodo: todos los `.cpp` compilan (verificación de sintaxis y tipos) contra arduino-esp32 2.0.17 + NimBLE-Arduino 1.4.3
  con el compilador xtensa. No se enlazó ni se flasheó.
- Pruebas en el PC: las del MCU (`make -C tests`) y las del Nodo (`sh test/run_tests.sh`, que ahora incluye la prueba
  de carga de 6 h), además de las pruebas nuevas de causa de reinicio, RSSI, cuota y JSON.
- **Pendiente con el equipo real** (no se puede verificar acá): que GPREGRET2 o la marca en NVS sobrevivan al reinicio
  por WDT en esta placa, el alcance real con +8/+9 dBm y el comportamiento con una microSD que se cuelga. Para el WDT se
  puede provocar uno a propósito con un build de prueba que bloquee un hilo supervisado.

## Archivos

MCU: `reset_diag.c/.h` (nuevos), `watchdog.c/.h`, `ble_gatt.c/.h`, `storage_sd.c/.h`, `ecg_analysis.c`, `session.c`,
`nvs_thresholds.c/.h`, `main.c`, `app_config.h`, `prj.conf`, `CMakeLists.txt`, `sd_format.h`, `python/read_holter.py`.
Nodo: `src/ble_client.cpp`, `src/holter_protocol.h`, `src/shared_state.*`, `src/telemetry_json.cpp`,
`data/app.js`, `data/holter_db.js`, `data/record.js`, `data/index.html`, `data/style.css`, pruebas en `test/`.

## Anexo (v2.3.0): presión contra el banco de pruebas (`presion.cpp`)

**Primera medición.** El planificador la lanza **60 s** después de iniciar el monitoreo (`NIBP_START_DELAY_S`). Después vienen
~4 s de auto-cero, el inflado, la retención y ~50 s de desinflado: el primer valor llega a los **~2 min**. Luego sigue cada 30 min
de día (7-23 h) y cada 60 min de noche.

**¿Avisaba si no podía medir?** Solo en parte. Abortada por una falla: sí, con su alarma (0x13, 0x14 o 0x16). Inválida: sí, como
«medición fallida». **Omitida** (batería baja o sin lectura reciente de batería, SAADC, cambio de estado): **no**; quedaba solo en el
log y en la SD, y la siguiente era al próximo slot (hasta 60 min). Ahora:
- Slow_Telemetry[36-41] lleva el resultado de cada intento (válida, inválida, abortada u omitida) con su motivo y los segundos hasta
  la próxima medición. El dashboard muestra, por ejemplo, «Primera medición de presión en 58 s» o «Medición de presión de las
  10:18: no realizada (batería baja) · próxima en ~30 min».
- Si la medición de arranque se omite por algo pasajero o sale inválida, se reintenta a los 2 min, también de noche. Con el pack
  bajo no se reintenta (alarma 0x11).

**Comparación de actuación.**

| | Banco (probado) | Firmware v2.2 | v2.3 |
|---|---|---|---|
| Portadora de la bomba | 20 kHz | 100 Hz (compartida) | 100 Hz (PWM0, configurable) |
| Arranque suave | 30 → 80 % en 1,5 s | 30 → 100 % en 0,35 s | 30 → 100 % en 1,5 s |
| Régimen | 80 % | 100 % | 100 % |
| Cerca del objetivo | sigue al 80 % y corta | baja hasta 45 % | baja hasta 65 % y vuelve a 100 % si se estanca 1 s |
| Portadora de la válvula | **10 Hz** | **100 Hz** (compartida) | **10 Hz** (PWM2) |
| Desinflado | PID de pendiente, meta 2 mmHg/s, apertura inicial 30 % | PI, meta 3 mmHg/s, sale de 98 % sellado a 7,5 %/s, tabla 88-93 % sellado | igual PI y meta, slew 15 %/s, I ±40 %, tabla a 10 Hz (20-65 % sellado) |

El arranque del firmware no era más débil que el del banco: llegaba al 100 % mucho antes. Los riesgos estaban en otra parte:
- El pico de arranque en 0,35 s podía llevar al boost de 6 V a su límite de corriente.
- Con 45 %, la bomba podía detenerse justo donde hay más contrapresión, sin llegar al objetivo.
- La válvula a 100 Hz probablemente no alcanzaba a moverse: un solenoide pequeño necesita varios ms para abrir. Con 88-93 % de
  sellado quedaban pulsos de 0,7-1,2 ms, y el lazo de desinflado no tenía un actuador lineal.

**Lo que NO cambió:** el cálculo de la presión (`nibp_algo.c`: envolvente, PAM en el máximo, PAS al 70 % y PAD al 65 %, filtros,
validaciones), la meta de 3 mmHg/s, Kp y Ki, los cortes de seguridad (COMP de hardware, corte por software, 180 s), la retención y la
detección de fallas.

**Pendiente en banco (VT-07/VT-20):**
- Que el rizado de 10 Hz de la válvula no ensucie la envolvente. Queda bajo el pasa-banda AC de 0,5-5 Hz y la separación mínima de
  0,2 s entre picos, pero hay que mirarlo en el registro crudo.
- La tasa real con la tabla nueva.
- El tiempo de inflado hasta 180 mmHg.
- Si la placa tiene un driver de compuerta como el del banco, probar la bomba a 20 kHz (`NIBP_PUMP_PWM_HZ`).


## Anexo (v2.4.0): anuncio BLE, batería al iniciar, réplica del detector de onda R

**Anuncio BLE en dos etapas** (`ble_gatt.c`, `BLE_ADV_*` en `app_config.h`). Rápido (30–60 ms) durante 45 s
tras encender y tras cada desconexión; después lento (500–700 ms), sin detenerse nunca. Unos 90 % menos de
corriente de anuncio en Reposo o sin el Nodo cerca. El Nodo lo sigue encontrando: su escaneo de 5 s
(30 ms cada 100 ms) ve ~8 anuncios, y la conexión directa por MAC escanea al 100 %.

**Batería al iniciar** (`session.c`, `battery_monitor.c`). La lectura de un monitoreo anterior se olvida al
cerrar cada sesión (`battery_monitor_forget`). Al iniciar se mide la batería ACTUAL (con VCC ya encendido): con
5 % o menos el inicio se cancela y se informa en Slow_Telemetry[42-44] (`START_RES_BATT_CRITICAL`, % medido);
el dashboard muestra «No se inició: batería crítica (x %)». Si no se puede leer, se inicia igual.

**Prueba de banco** `test_batt100.conf` (`CONFIG_HOLTER_TEST_BATT_FIXED_100`): batería fija en 100 % sin leer el
ADS1115 (ver README_PROGRAMACION.md). Solo para el banco.

**Réplica exacta del detector de onda R en el navegador** (`Nodo/data/holter_db.js`, `McuEcgReplica`):
- Formato de la SD v4 (`sd_format.h`): cada muestra de ECG lleva el código ADC (bits 13..0), el latido informado
  por el detector del Holter en esa muestra (bit 14) y el electrodo suelto muestra a muestra (bit 15). `read_holter.py`
  y el dashboard enmascaran el código; los archivos v3 se siguen leyendo.
- El análisis trabaja sobre el código acotado a 0..16383 (el mismo que se guarda), el firmware se compila sin FMA
  (`-ffp-contract=off`) y los coeficientes de los filtros se diseñan en double: la réplica en JavaScript (float32 con
  `Math.fround`) da los mismos latidos, en la misma muestra y con la misma FC, bit a bit.
- Verificación: `make -C tests golden` corre `ecg_analysis.c` real sobre 10 min de ECG sintético exigente
  (extrasístoles, pausas, ruido muscular, electrodo suelto, saturación, saltos, códigos negativos, buffers perdidos)
  y `Nodo/test/test_mcu_replica.js` exige coincidencia exacta (732/732 latidos y FC), también tras recargar la página
  a mitad. En terreno, el dashboard compara la réplica con las marcas del bit 14 («réplica = Holter»).
- En el ECG completo: ▼ = latidos del Holter (réplica), ● = detector del navegador, con el conteo de coincidencias
  a ±50 ms en la ventana. Naranjo = la réplica no coincide con la marca del Holter (no debería ocurrir).
- Límites: exacta desde la muestra 0 de la sesión (un archivo reabierto tras un error de la SD queda «aproximada»);
  un bloque que la SD perdió con la cola llena (no el SAADC) hace divergir la réplica hasta que el detector se
  reacomoda — las marcas del Holter lo dejan a la vista.
