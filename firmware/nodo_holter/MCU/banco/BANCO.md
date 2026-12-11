# Firmware de banco: pruebas de hardware por etapas

Herramienta de **pruebas de hardware**, no de monitoreo. Cada dominio de alimentación y cada etapa se enciende y se prueba
por separado desde un dashboard servido por el Nodo. No hay sesión, alarmas, planificador de presión ni Apagado Seguro.
**Una falla detectada es un indicador**: nada se apaga ni se bloquea solo. Las únicas excepciones son las que se configuran
desde el dashboard: qué hacer si se pierde el enlace y el PARO local con SW1/SW2.

Son tres piezas, cada una con su propio build:

| Pieza | Dónde | Cómo se carga |
|---|---|---|
| Firmware del Holter | `MCU/banco/` + `banco.conf` | Build Configuration aparte (`build_banco`) |
| Nodo de banco (puente BLE ↔ WebSocket) | `Nodo/src/banco/` | `pio run -e banco -t upload` |
| Dashboard | `Nodo/data_banco/` | `pio run -e banco -t uploadfs` |

Desde el computador o el teléfono: conectarse al AP **`banco_g2`** (clave `clave_segura`) y abrir `http://192.168.4.1`.
Con `http://192.168.4.1/?sim=1` el dashboard usa un Holter **simulado** en el navegador, para probarlo sin hardware.

## Compilar y cargar

**Holter (Pro Micro, UF2):** una segunda Build Configuration con el fragmento extra `banco.conf`, en su propia carpeta:

    west build -d build_banco -b promicro_nrf52840/nrf52840/uf2 . -- \
      -DDTC_OVERLAY_FILE="promicro_nrf52840.overlay;usb_console.overlay" \
      -DEXTRA_CONF_FILE="promicro_nrf52840_uf2.conf;banco.conf"

Se arrastra `build_banco/zephyr/zephyr.uf2` a la unidad del bootloader. En la DK: `west build -d build_banco -b
nrf52840dk/nrf52840 . -- -DEXTRA_CONF_FILE=banco.conf`.

- **Volver al firmware de monitoreo:** flashear `build/zephyr/zephyr.uf2`.
- **Ojo con la carpeta:** Zephyr recuerda `EXTRA_CONF_FILE` dentro de cada carpeta de build. El banco va siempre en
  `build_banco`. Si se reutiliza otra carpeta, compilar con *pristine*.
- **Cómo saber cuál es cuál:** el build imprime `WARNING: FIRMWARE DE BANCO`, `zephyr/.config` dice
  `CONFIG_HOLTER_BANCO=y` y el equipo se anuncia como **`Holter-BANCO`**.

**Nodo:** `pio run -e banco -t upload && pio run -e banco -t uploadfs`.
Para volver al Nodo Cuidador: `pio run -t upload && pio run -t uploadfs`. `default_envs` es el Cuidador, así que
`pio run` sin `-e` nunca carga el de banco.

**Coexistencia con producción:** el banco usa otro servicio BLE (`9c9b00xx`, producción `9c9a00xx`), otro nombre y otra
dirección (la de fábrica con un byte cambiado). Un Nodo Cuidador encendido no se conecta a un Holter de banco, y el Nodo de
banco tampoco a uno de producción.

## Qué reutiliza y qué es nuevo

- **Sin cambios, de producción:** `vcc.c`, `i2c_bus.c` y `unused_pins.c`, más los pines de `holter_common.dtsi` y las
  constantes de `app_config.h`. También `sd_format.c` y `crc16.c`, para que el `.BIN` del banco sea idéntico al de
  producción. La fase de presión sumará `nibp_algo.c` y `nibp_health.c`, que tampoco dependen de la sesión.
- **Nuevo (`MCU/banco/`):**

| Archivo | Qué hace |
|---|---|
| `banco_proto.h` | Contrato BLE: UUID, órdenes, respuestas, bloques de estado, log (C puro) |
| `banco_params.h` | Tabla única de parámetros. El dashboard la lee del Holter y no la duplica |
| `banco_codec.c` | Armado de los mensajes (C puro, probado en el PC) |
| `banco_param.c` | Valores vigentes (RAM). `BUILD_ASSERT`: los valores por defecto son los de `app_config.h` |
| `banco_core.c` | Hilo núcleo: órdenes, estado y política ante la pérdida del enlace |
| `banco_ble.c` | Servicio GATT, advertising, dirección propia, permisos de notificación |
| `banco_log.c` | Backend de log: todo `LOG_*` también por BLE, a la consola del dashboard |
| `banco_alim.c` | VCC (P0.13) y divisor de batería (P1.00) |
| `banco_act.c` | Riel (P0.09), bomba (PWM0) y válvula (PWM2) con todo configurable en caliente |
| `banco_io.c` | SW1 / SW2: estado, pulsaciones y PARO local |
| `banco_ui.c` | LED rojo y buzzer (frecuencia y duración) |
| `banco_sen.c` | Muestreo SAADC por registros (ECG, presión DC y AC), lead-off, promedios y `STREAM` |
| `banco_ecg.c` | Cadena de filtros y detector de onda R de producción sobre el ECG (FC, calidad, marcas R) |
| `banco_i2c.c` | Escaneo y recuperación del bus, ADS1015 (batería), DS3231, LSM6DS3 y OLED |
| `banco_sd.c` | Hilo de la microSD: info, prueba de escritura y lectura, `.BIN` real, listado y borrado |

`nibp_hw.c` **no** se usa en el banco. Sus protecciones están fijadas al compilar: válvula NA obligatoria, rechazo de duty
sin riel, frecuencias y rampa fijas. `banco_act.c` hace lo mismo con todo configurable.

## Lo que hay en esta versión

- **Dominios de alimentación.** VCC, P1.00 y el riel se encienden y apagan a mano, sin condiciones. Al cortar VCC se
  sigue el orden de producción (I2C suspendido, SPI suspendido, CS desconectado y recién entonces VCC), para no alimentar
  los chips por los diodos ESD de sus pines.
- **Actuadores en manual.**
  - Bomba: duty de 0 a 100 % en décimas.
  - Válvula: por % sellado (según su lógica NA/NC) o por duty eléctrico crudo.
  - Parámetros que se aplican en caliente: frecuencia y polaridad del PWM de cada uno, y lógica de la válvula.
  - Se acepta duty con el riel apagado; solo se marca el indicador.
  - «Bomba 0 y válvula abierta» y «Apagar y vaciar» son botones aparte.
- **Apagar y vaciar.** Lo usan el PARO, el PARO local y la política de enlace:
  - pone la bomba en 0 y abre la válvula según su lógica;
  - con NA corta el riel en el acto (sin energía la válvula queda abierta);
  - con NC deja el riel encendido `Válvula abierta antes de cortar el riel` ms y recién entonces lo corta;
  - con NC y el riel ya apagado, no lo enciende: lo informa en el log.
- **Pérdida del enlace.** La política es configurable: mantener, parar bomba, o apagar y vaciar (por defecto).
  - Cuenta como pérdida que se caiga el BLE, o que el BLE siga pero el dashboard deje de mandar keepalive por más del plazo
    configurado (pestaña cerrada, WiFi caído, teléfono con la pantalla apagada).
  - Solo actúa si hay actuadores activos. La pérdida queda registrada igual: tipo, hora y acción aplicada.
  - Un navegador con la pestaña en segundo plano por varios minutos espacia sus temporizadores, y eso cuenta como pérdida
    del keepalive.
- **Botones.** Muestra SW1 y SW2 en vivo con su contador de pulsaciones. Con «PARO con SW1 o SW2 mantenido» en Sí,
  mantener cualquiera de los dos hace un PARO local.
  - SW1 usa la configuración de producción (pull-up interno, presionado = 0 V).
  - SW2 se configura en caliente con dos parámetros del grupo Sistema: «SW2: resistencia interna del pin»
    (Ninguna / Pull-up / Pull-down) y «SW2 presionado deja el pin en» (0 V / 3,3 V). Por defecto: sin resistencia
    interna y activo con 3,3 V, porque la placa de interfaz deja la línea en ~1,5 V con el pull-up (tiene ~10 kΩ a
    GND). Al cambiarlos, el log dice la configuración nueva y el nivel real del pin.
- **Parámetros.**
  - Viven en la RAM del Holter: al reiniciarlo vuelven a los valores por defecto (los de producción, salvo SW2).
  - El dashboard guarda y carga presets (JSON) y vuelve a los valores de producción con un botón.
  - Escribe el bloque para `app_config.h` con lo que se sintonizó, y avisa cuando un valor exige cambiar código de
    producción (válvula NC, polaridad invertida).
- **Interfaz.** LED rojo encendido o apagado y buzzer con frecuencia (20 a 20000 Hz) y duración; el PARO también lo
  calla. El LED azul cuelga de VCC: se prueba encendiendo VCC.
- **Señales analógicas.** Muestrea ECG (AIN7, P0.31), presión DC (AIN0, P0.02) y presión AC (AIN5, P0.29) a 50–500 Hz:
  - SAADC de 14 bits, sobremuestreo x16, ganancia 1/6 con referencia interna (0 a 3,6 V);
  - gráficos en vivo por `STREAM`, promedios cada medio segundo, saturación y lead-off LO+/LO−;
  - «Cero de presión» guarda el promedio DC actual como cero; mmHg con `Cero DC` y `mV por mmHg`;
  - el dashboard guarda los últimos 60 s en CSV. Si el BLE no da abasto se descartan mensajes (se cuentan como
    perdidos) y las respuestas y el estado siguen pasando: las señales dejan siempre 2 permisos de notificación libres.
- **ECG (análisis de producción, `banco_ecg.c`).** Con el ECG muestreado a 250 Hz corre la misma cadena de
  `ecg_analysis.c` (notch 50/100 Hz, pasaaltos 7 Hz, FIR 25 Hz para detectar; pasaaltos 0,5 Hz y FIR 40 Hz para
  graficar), el mismo detector de onda R y la misma FC por mediana de 5 R-R, con los reinicios por electrodo suelto,
  saturación y saltos. `make -C tests bancoecg` comprueba contra el vector golden de producción que da las mismas
  ondas R en la misma muestra y la misma FC. El estado trae FC, latidos, último R-R, R-R descartados, QRS/ruido
  (spk/nrm; producción exige 6) y la amplitud del ECG filtrado; el STREAM puede llevar el ECG filtrado (canal 0x08)
  y las marcas de onda R (0x10). No levanta alarmas.
- **Bus I2C (necesita VCC).**
  - Escaneo de 0x08 a 0x77 con el nombre de cada chip conocido (OLED 0x3C, ADS1015 0x48, DS3231 0x68, LSM6DS3 0x6A/0x6B).
  - Batería: lectura del ADS1015 (AIN0) con el divisor P1.00 encendido; muestra el crudo, el pin y el pack según
    `Relación del divisor`.
  - RTC: hora, OSF y temperatura; «Poner hora del PC». Sin pila de respaldo (VBAT a GND) pierde la hora en cada corte
    de VCC y marca OSF.
  - IMU: dirección, WHO_AM_I (0x69), acelerómetro, giroscopio y temperatura.
  - OLED: apagar, patrón de prueba, llenar o un texto.
  - «Recuperar bus»: nueve pulsos de reloj para soltar un esclavo que dejó SDA abajo.
  - Líneas SDA / SCL: el nRF las lee como entradas unos 200 ms (% del tiempo en alto y flancos). «Soltar pines»
    suspende el TWIM y deja P0.06/P0.08 como entradas sin pull: si con el nRF fuera del bus las líneas siguen mal, la
    carga está en la placa. «Reconectar» (o un ciclo de VCC) devuelve los pines al TWIM.
- **microSD (necesita VCC).** Corre en su propio hilo; la respuesta llega al terminar y, si falla, dice en qué etapa
  (init, montaje, abrir, escribir, leer, comparar, ADC o VCC):
  - Info: sectores, tamaño, MB totales y libres;
  - Prueba: escribe `BANCO.TST` de N KB con un patrón, lo lee y lo compara, con tiempos;
  - Grabar `.BIN`: `BANCOnn.BIN` de N segundos en el formato de producción (cabecera con la hora del RTC, ECG a
    250 Hz, presión a 50 Hz, cierre). Arranca las señales a 250 Hz si están detenidas. Se valida en el PC con
    `read_holter.py`;
  - Listado de la raíz y borrado (solo archivos `BANCO*`).
 Log del Holter, del Nodo y del dashboard (cada orden con su respuesta). Se filtra por nivel y se descarga
  como `.txt`.
- **Sistema.** Firmware, causa del último reinicio y tiempo encendido. Un error fatal reinicia el equipo
  (`CONFIG_RESET_ON_FATAL_ERROR`), y al reiniciar todo parte apagado.

Regla del firmware: el hilo núcleo nunca bloquea más de unos ms. Lo que tarda (microSD, I2C, lazos de presión) va en su
propio hilo o workqueue, para que una etapa colgada no detenga a las demás ni al PARO.

## Protocolo

El detalle está en `banco_proto.h`. En resumen:

| Característica | Tipo | Contenido |
|---|---|---|
| `CMD` | write | `[seq][op][args]` |
| `RESP` | notify | `[seq][op][rc i8][errno i16][datos]` |
| `STATUS` | notify, cada «Periodo del estado» y en cada cambio | `[ver][t_ms]` + bloques `[etapa][len][estado][ind u16][datos]` |
| `LOG` | notify | `[nivel][t_ms][texto]` |
| `STREAM` | notify | `[tipo=1][seq u16][t_ms u32][fs u16][canales][n][códigos u16 intercalados]` |

- **Etapas desconocidas.** Un bloque de una etapa que el dashboard no conoce se muestra igual, con su estado e
  indicadores.
- **Papel del Nodo.** Es transparente: reenvía cada notificación al WebSocket como `[canal][payload]` y cada mensaje
  binario del navegador a `CMD`. Solo hace tres cosas por su cuenta:
  - pone el PARO adelante de la cola;
  - convierte el texto `k` en keepalive;
  - responde con `rc = -7` una orden que no llegó al Holter.
- **Agregar una prueba nueva** = firmware + `banco_proto.js`, sin volver a flashear el ESP32 (solo `uploadfs`).

## Pruebas en el PC

- `make -C tests banco`:
  - prueba `banco_codec.c` real;
  - escribe el vector común `Nodo/test/fixtures/banco_vector.json` (mensajes en hexadecimal con sus valores, y la tabla de
    parámetros completa).
- `node Nodo/test/test_banco_proto.js`: decodifica ese vector con `data_banco/banco_proto.js` y exige los mismos valores.
  Un cambio de formato en un solo lado hace fallar una de las dos pruebas.
- `node Nodo/test/test_banco_dashboard.js`: el dashboard real en jsdom contra el Holter simulado, con dominios,
  actuadores, lógica NC, PARO con vaciado, pérdida del keepalive, parámetros, presets de producción, botones, interfaz,
  I2C, microSD, señales y CSV. También comprueba que la tabla del simulador sea la del firmware.

## Fases siguientes

| Fase | Contenido | Constante o pendiente que resuelve |
|---|---|---|
| Presión | Lazos (PI de producción con `nibp_algo.c` y PID del banco); ciclo guiado; COMP armable; detectores de `nibp_health.c` como indicadores | `NIBP_DC_ZERO_MV`, `NIBP_RAIL_SETTLE_MS`, VT-06/07/19/20 |
| Integración | Todo junto con el consumo real y los ciclos de VCC | Pendientes de banco del README |
