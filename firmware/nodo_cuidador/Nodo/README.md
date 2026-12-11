# Nodo Cuidador — IEE2913

Firmware del Nodo Cuidador (ESP32-WROOM-32, PlatformIO + Arduino). Se conecta por BLE al
Holter, y expone un dashboard web en un Access Point propio (`http://192.168.4.1`).

## Compilar y cargar

```
pio run -t upload      # firmware
pio run -t uploadfs    # dashboard: data/ comprimido en gzip (data_gz/, tools/gzip_data.py) -> LittleFS
pio device monitor     # 115200
```

Versiones de plataforma y librerías fijadas en `platformio.ini` (build reproducible).
Credenciales del AP, PIN del Modo Técnico, bloqueo por intentos y `REQUIRE_PIN_FOR_STOP`: `src/config.h`
(valores de desarrollo; cambiarlos antes de un despliegue real).

Pruebas en el PC (sin ESP32): `sh test/run_tests.sh` (detección de huecos del ECG, los módulos `alarm_table`,
`shared_state` y `telemetry_json` reales y la lógica del histórico `sd_sync.h` con stubs de Arduino/FreeRTOS, el dashboard
real en jsdom, el módulo del histórico `holter_db.js` y el registro de la sesión (`record.js`) con IndexedDB simulada; los tres últimos
necesitan `npm i jsdom fake-indexeddb`). **El firmware completo no se compiló con PlatformIO** (`ble_client.cpp`, `ble_commands.cpp` y
`web_server.cpp` solo se revisaron a mano): el primer `pio run` puede mostrar errores que esta revisión no ve.

## Estructura

| Archivo | Contenido |
|---|---|
| `src/holter_protocol.h` | Contrato BLE con el Holter: UUID, formatos de paquete (`Slow_Telemetry` de 45 B con flags, estado de la SD, tamaño del índice prioritario, estado del borrado de la SD, causa del último reinicio del Holter y resultado del último intento de presión, `Session_Control` de 1 u 8 B, `SD_Sync_Request`/`SD_Sync_Data`), códigos de alarma |
| `src/sd_sync.h` | Histórico de la SD, lógica pura (probada en PC): CRC de trama, rearmado de fragmentos de `SD_Sync_Data` y control de pedidos al Holter (`SyncCtl`) |
| `src/alarm_table.*` | Tabla única de alarmas: nombre, unidad, rango entero y valor por defecto de cada umbral; validación previa al envío; recuerda en NVS el último umbral enviado; la sirve `GET /api/alarms` |
| `src/ecg_gap.h` | Detección de huecos del ECG por los contadores del Nodo y del Holter (sin dependencias, probada en PC) |
| `src/calendar_util.h` | Validación de la hora de inicio que envía el navegador |
| `src/shared_state.*` | Estado compartido: `Telemetry` (mutex), cola de ECG, cola de comandos GATT |
| `src/ble_client.*` | Tarea BLE: escaneo/conexión/reconexión, MAC en NVS, suscripciones y callbacks de notificación |
| `src/ble_commands.*` | Escrituras GATT hacia el Holter (ACK, umbrales, sesión) y su resultado |
| `src/heartbeat.*` | Vigilancia de comunicación (alarma local 0x15) y LED de enlace |
| `src/telemetry_json.*` | Serialización del mensaje WebSocket |
| `src/web_server.*` | AP WiFi, rutas HTTP, WebSocket y tarea de difusión |
| `src/ws_fanout.h` | Envío del WebSocket por cliente: uno atascado no frena a los demás y se cierra a los 5 s |
| `src/session_mark.h` | Marcas `#SES,start/stop` por serial (para `log_serial.py`) |
| `src/test_mode.h`, `src/test_ble.*` | Modo prueba (validación): se enciende con los pings del dashboard con `?test=1`; registro de llegadas por serial |
| `src/banco/`, `data_banco/` | **Nodo de banco** (env `banco`): puente BLE ↔ WebSocket hacia el firmware de banco del Holter y su dashboard de pruebas de hardware (ver abajo) |
| `data/` | Monitor en vivo (`index.html`, `app.js`, `style.css`) y registro de la sesión: `holter_db.js` (formato de la SD, IndexedDB, procesamiento local y motor de sincronización) y `record.js` (presión completa, ECG completo navegable, eventos); `test_mode.js` (solo con `?test=1`) |

Reparto de tareas: núcleo 0 = `BLE_Client`, `Heartbeat`; núcleo 1 = `async_tcp`, `WS_Broadcast`.

**Varios navegadores a la vez** (`src/ws_fanout.h`): la telemetría se envía cliente por cliente. Un cliente que deja de
leer (pestaña congelada por el navegador, teléfono con la pantalla apagada) no congela a los demás: se le saltan los
mensajes (su ECG se corta con `ecg_gap`) y a los 5 s se cierra. El dashboard, a su vez, se reconecta solo si pasa 4 s con el
socket abierto y sin telemetría, en vez de seguir mostrando el último estado como actual.

## API HTTP (prefijo `/api`)

| Ruta | Cuerpo | Notas |
|---|---|---|
| `GET /api/alarms` | — | Tabla de alarmas (nombre, y para las configurables: unidad, rango, valor por defecto y `cur`, el último umbral que el Nodo envió) |
| `GET /api/config` | — | `{"pin_for_stop": bool}` (`REQUIRE_PIN_FOR_STOP`): si es true el diálogo de Detener pide el PIN |
| `POST /api/ack` | `{"code": 0..255}` | 503 si no hay enlace con el Holter |
| `POST /api/pin` | `{"pin": "..."}` | Valida el PIN del Modo Técnico (429 tras `PIN_MAX_FAILS` errores). El dashboard no muestra los umbrales hasta recibir 200 |
| `POST /api/threshold` | `{"pin","alarm_code","value"}` | Solo enteros dentro del rango de la tabla, y orden entre umbrales (bradicardia < taquicardia, PAS baja < PAS alta). 400 con el motivo si no cumple |
| `POST /api/sync` | `{"session","file","from","prio"}` | Qué le falta al navegador del archivo que graba el Holter: `from` = primera trama faltante (ECG en orden) y `prio` = primer rango faltante del índice prioritario (presión y eventos, que se sirven antes). `session` 0 = dejar de pedir. Sin PIN (solo lectura). Las tramas llegan por el WebSocket como mensajes binarios |
| `POST /api/sd_erase` | `{"pin"}` | Borra los registros (.BIN) de la microSD del Holter (Modo Técnico). Solo en Reposo: 409 con monitoreo en curso u ocupado; 403/429 PIN. El avance y el resultado llegan por el WebSocket en `sd_erase` (`running` → `ok`/`fail`, con los archivos borrados) |
| `POST /api/session` | `{"action":"stop"}` (con `"pin"` si `REQUIRE_PIN_FOR_STOP`) o `{"action":"start","y","mo","d","h","mi","s"}` | El inicio lleva la hora local del navegador y el Holter la programa en su RTC. 400 hora inválida, 403/429 PIN incorrecto o bloqueado (solo Detener con PIN exigido), 409 batería crítica (≤ `START_MIN_BATT_PCT`) u ocupado (otro comando de sesión en curso; **iniciar** además espera a que termine la estabilización del ECG, **detener** no) |

El resultado real de cada comando (lo que el Holter aceptó o rechazó) llega por el WebSocket
en `cmds`. El formato completo del mensaje está documentado en `src/telemetry_json.h`.

## Pantalla

- **Tema día/noche:** botón **Auto / Día / Noche** en la barra superior (Auto sigue al sistema; la elección se recuerda en el navegador). Los colores salen de variables CSS (`style.css`); los gráficos las leen de ahí (`cssVar` en `app.js`), así que un tema nuevo se define solo en el CSS.
- **Monitor en vivo** (arriba): barra de alarmas roja (fisiológicas: FC, presión y la alarma manual 0x06 del botón del paciente, primero) o ámbar (técnicas); ECG en
  vivo sobre papel milimetrado; FC en verde y PANI en cian, cada uno con sus límites de alarma (el último umbral enviado);
  batería, estado de electrodos/bomba/válvula/SD; Iniciar/Detener; hora y tiempo de monitoreo en la barra superior.
  Con un electrodo suelto, el ícono dice cuál («Electrodo + suelto», «Electrodo − suelto» o «Electrodos + y − sueltos»:
  entradas +IN / −IN del AD8232) y la alarma 0x10 del banner lo agrega entre paréntesis; **solo** mientras llega ese dato
  por la telemetría (sin dato vigente queda «Electrodos» como siempre).
- **Registro de la sesión** (debajo del monitor):
  - *Presión completa*: la curva de manga de **todos** los ciclos uno tras otro, con el tiempo entre ciclos comprimido en
    un separador ("+29 min"), y una franja en tiempo real que ubica cada ciclo en la sesión. Arrastrar, Ctrl + rueda,
    ◀/▶ Ciclo, Todos, Último. Por ciclo: PAS/PAM/PAD del Holter sobre la curva, oscilaciones, estimación local, tasa de
    desinflado, y "Ver ECG de este ciclo".
  - *ECG completo*: navegador de toda la sesión (FC, cobertura copiada, ciclos, alarmas, lo que falta copiar) con una
    ventana arrastrable; trazo en una sola fila donde la **ventana es el zoom** (5 s, 10 s, 30 s, 1, 2 o 5 min): con
    5–10 s se ve como papel de 25 mm/s; con varios minutos se recorre el pasado rápido. Filtrado 0,5–40 Hz de fase cero,
    con los latidos y la FC latido a latido (los ● se omiten cuando la ventana es tan larga que se vuelven una línea). ◀ ▶ por ventana, ±1 min, evento anterior/siguiente, "Ir a" una hora.
    Selector **Señal**: 0,5–40 Hz + notch de 50 Hz (por defecto al abrir la página), 0,5–40 Hz sin notch, o cruda
    (menos la mediana de cada tramo continuo). Los latidos ● son los mismos en los tres modos.
  - *Eventos*, con acceso al ECG de cada uno.
- **Modo técnico** (con PIN): umbrales de alarma y **Borrar registros de la microSD** (dos clics; solo con el monitoreo
  detenido). Borra los .BIN de la tarjeta del Holter, no lo ya copiado a este navegador. **Exportar .BIN** descarga un archivo idéntico al de la tarjeta
    (`MCU/python/read_holter.py` lo lee).

## Histórico de la SD

Todo lo que el Holter graba en su microSD (ECG y presión crudos, mediciones, alarmas, eventos) se copia **con prioridad
baja** al navegador del cuidador mientras el dashboard está abierto, sin esperar a que termine el monitoreo. El ECG y la
presión del monitor siguen siendo **solo en vivo**. Orden de la copia: primero **la presión y los eventos** (índice
prioritario del Holter: unas pocas tramas por hora), después **el ECG** en orden, desde la primera trama que falte
hacia el final. Así, aunque el navegador se abra horas después de iniciar el monitoreo, la presión completa está en
segundos y el ECG se va completando de izquierda a derecha (el navegador muestra lo que falta como "por copiar").

- El Nodo no guarda nada: retransmite. Lo que ya está copiado vive en la IndexedDB del navegador (en ese computador).
- Solo se puede copiar el archivo **en curso** (en Reposo la SD no tiene alimentación). Al Detener, el dashboard avisa si
  todavía faltan minutos por copiar: esa parte queda solo en la tarjeta.
- Diseño, protocolo, caudal, RAM y limitaciones: `MCU/SINCRONIZACION_HISTORICO.md`.

## Modo prueba (validación cuantitativa)

Para la sesión de `MCU/PROTOCOLO_VALIDACION.md`. **No hay un firmware aparte**: va siempre compilado y se enciende solo
al abrir el dashboard con **`?test=1`** (`http://<ip del Nodo>/?test=1`). Esa página manda un ping por el WebSocket cada
1 s (`p,<id>`; el Nodo responde `P,<id>,<µs>` con su reloj), y el modo se apaga solo 10 s después del último ping.
Apagado, el modo no deja rastro: el JSON no lleva campos de prueba (lo comprueba `test/host`) y no imprime nada
extra por serial.

Encendido:
- **Serial del Nodo** (115200; grabarlo con `MCU/python/log_serial.py COMx`): una línea `R,<t_us>,<seq>` por cada
  paquete de ECG que llega (hora de llegada al callback BLE y contador del Holter), más `#TEST,on/off`.
- **JSON**: agrega al final `ecg_seqs`, el contador de cada paquete del lote.
- **Navegador** (`data/test_mode.js`): un panel «MODO PRUEBA» con el botón **Descargar CSV de prueba**. Mantener la pestaña
  en primer plano y no recargarla, porque los datos están en memoria.

**Marcas de sesión** (siempre, con o sin modo prueba; `src/session_mark.h`): el serial imprime `#SES,start,<id>` al
Iniciar, `#SES,stop,<id>` al volver a Reposo y `#SES,start,<id>,late` si el Nodo arranca con la sesión ya en curso. Un corte
del BLE no cuenta como fin. `log_serial.py` las usa para guardar cada monitoreo en su propio `sesion_*.log`.

Con el log, el CSV y el .BIN, `MCU/python/validacion/informe.py` calcula la entrega de paquetes y las latencias.
Archivos: `src/test_mode.h` (lógica pura), `src/test_ble.h/.cpp`, `src/session_mark.h`, `data/test_mode.js`.

## Cosas a tener en cuenta

- Sin Holter, con telemetría lenta de más de 10 s, o con el Holter en reposo (sin monitoreo), el dashboard muestra `--` (el Nodo envía `null`). En reposo el Holter tiene VCC cortado y ningún periférico responde.
- El estado de la sesión viene en el byte 19 de `Slow_Telemetry` (`SF_*` en `holter_protocol.h`). Si el Holter envía paquetes de 19 B (firmware anterior), el estado queda desconocido (`session: null`) y el dashboard no asume reposo.
- Enlace BLE: el JSON trae `rssi` (dBm de la conexión, medido por el Nodo cada 2 s; `null` sin enlace) y `link_drops`
  (caídas del enlace desde que arrancó el Nodo). El indicador de conexión dice «señal buena» (≥ −70 dBm), «regular» (hasta
  −85 dBm) o «débil» (ámbar: cortes probables); el valor exacto y las caídas van en su texto emergente. Sirve para probar el
  alcance en terreno: caminar con el Holter y mirar dónde pasa a «débil».
- Causa del último reinicio del Holter: `reset: { kind, detail }` (`RESET_KIND_*` en `holter_protocol.h`, bytes 34-35 de
  `Slow_Telemetry`). Si la sesión se cortó por un reinicio, el aviso del dashboard dice por qué: corte de alimentación
  (cable, conector, batería), watchdog (con el hilo que se colgó) o error fatal (razón e hilo). `null` con un Holter de
  firmware anterior.
- Presión: `nibp_last: { result, reason, seq }` es el resultado del último INTENTO (`NIBP_RES_*`: válida, inválida,
  abortada u omitida, con su motivo) y `nibp_next_s` los segundos hasta la próxima medición. El dashboard avisa así también
  una medición que no se pudo hacer (p. ej. «no realizada (batería baja)») y muestra «Primera medición de presión en 58 s».
- No hay sincronización manual de la hora: cada "Iniciar monitoreo" envía la del navegador y el dashboard informa junto al botón cuando el Holter confirma que la programó.
- El ECG viaja por una cola de 16 paquetes (3,2 s). Fast_Telemetry mide 102 B: 50 muestras (rama de 0,5-40 Hz del
  Holter) + un contador de paquete u16 al final. El mensaje lleva `ecg_gap: true` si la cola se desborda (el Nodo
  descarta lo más antiguo) **o** si el contador del Holter salta (paquete perdido en el Holter o en el aire, p. ej. por la
  coexistencia WiFi/BLE); el dashboard corta la línea en ese punto. Los paquetes de 100 B de un firmware anterior se
  aceptan, sin contador.
- Presión: el JSON trae `nibp_measuring` y `nibp_last_valid` (bits 6 y 7 de `Slow_Telemetry[19]`). Mientras mide, PAS/PAD/PAM van
  en `null` y el dashboard muestra «Midiendo presión…». `nibp_last_valid` solo vale en el flanco de bajada de
  `nibp_measuring`; el Nodo no tiene reloj, así que la hora de «Última lectura válida» es la del navegador en ese flanco (una
  página abierta justo después de terminar un ciclo no la conoce).
- Alarmas: tras un ACK el Nodo quita la alarma del banner y el Holter **no** la vuelve a notificar mientras siga activa. Lo que
  `fault` (`FAULT_BIT_*`) y `electrode` indican como activo y ya no está en el banner se muestra aparte como «Confirmada, sigue
  activa». Las alarmas de FC y presión no tienen bit de falla, así que tras su ACK no hay forma de saber que siguen activas.
- Umbrales: el Holter no permite leer los suyos. El Nodo recuerda en su NVS (`holter_thr`) el último valor que le envió con
  éxito y lo usa para validar el orden entre umbrales y para mostrar «último enviado» en el Modo Técnico; vuelve a los defaults
  si se conecta a un Holter con otra MAC. Puede estar desactualizado si otro cliente cambió un valor o el Holter volvió a sus
  defaults (el Holter igualmente rechaza lo inválido).
- Seguridad (prototipo): el enlace BLE del Holter no tiene emparejamiento (`CONFIG_BT_SMP=n`) y `/api/ack` no pide PIN. Detener se
  puede proteger con `REQUIRE_PIN_FOR_STOP` (por defecto 0, para que un Detener de emergencia no dependa del PIN).
- Mensaje binario del WebSocket (histórico, versión 2): `'S' | 2 | session u32 | file u8 | trama u32 | rango u32 | 512 B`
  (rango = posición en el índice prioritario, 0xFFFFFFFF para el ECG en orden) (`SYNC_WS_*` en
  `src/sd_sync.h` ↔ `WS_*` en `data/holter_db.js`). El formato de la trama es el de `MCU/sd_format.h` (lo lee `holter_db.js`).
- Tablas espejo que hay que mantener en sincronía a mano: la tabla de alarmas y rangos (`alarm_table.cpp` ↔ `MCU/nvs_thresholds.c`; el dashboard la lee de `/api/alarms`, no la duplica), tipos y motivos de comando (`shared_state.h` ↔ `CMD_*` en `app.js`), y el plazo de
  espera de comandos (`GATT_WRITE_MAX_AGE_MS` ↔ `CMD_TIMEOUT_MS`).
- Con la tabla de particiones por defecto el firmware ocupa ~88 % de su partición; ver la línea
  opcional `board_build.partitions` en `platformio.ini`.

## Nodo de banco (pruebas de hardware)

Otro firmware para el mismo ESP32, para probar el hardware del Holter etapa por etapa junto con el firmware de banco del
MCU (`MCU/banco.conf`, guía completa en `MCU/banco/BANCO.md`). No es el Nodo Cuidador: no hay alarmas, sesión ni histórico.

    pio run -e banco -t upload && pio run -e banco -t uploadfs     # Nodo de banco
    pio run -t upload && pio run -t uploadfs                       # volver al Nodo Cuidador

`default_envs` es el Nodo Cuidador: `pio run` sin `-e` nunca carga el de banco. El env `banco` hereda plataforma y
librerías de `esp32dev`, compila solo `src/banco/` y `tools/gzip_data.py` sube `data_banco/` en vez de `data/`.

- AP **`banco_g2`** (clave `clave_segura`), dashboard en `http://192.168.4.1` (con `?sim=1`, contra un Holter simulado
  en el navegador).
- **Puente transparente** (`src/banco/banco_nodo.h`): busca a `Holter-BANCO` por nombre o servicio (`9c9b0001-…`), exige
  MTU ≥ 200 y reenvía cada notificación al WebSocket como mensaje binario `[canal][payload]`. Cada mensaje binario del
  navegador va a `CMD` tal cual.
- **Lo único que el Nodo interpreta:**
  - el PARO pasa adelante de la cola;
  - el texto `k` del navegador se reenvía como keepalive (a lo sumo uno cada 500 ms);
  - una orden que no llega al Holter se responde con `rc = -7`, para que el navegador no espere.
- Cada 1 s envía su propio estado como JSON de texto: enlace, MAC del Holter, RSSI, MTU, caídas y mensajes descartados.
- **Decodificación:** vive entera en el navegador (`data_banco/banco_proto.js`). Agregar una prueba no exige volver a
  flashear el ESP32.
- **Pruebas en el PC:** `node test/test_banco_proto.js` (contra el vector del firmware real) y
  `node test/test_banco_dashboard.js` (dashboard real en jsdom contra el Holter simulado). Las dos corren en
  `test/run_tests.sh`.
