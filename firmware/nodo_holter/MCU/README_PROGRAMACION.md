# Cómo programar la SuperMini / Pro Micro nRF52840 — 2 métodos

Importante primero: **el método de flasheo no se elige en el código ni en
tiempo de ejecución.** Es una decisión que se fija al compilar/enlazar el
firmware, porque cambia la dirección de flash donde arranca la aplicación,
y eso tiene que coincidir con lo que el bootloader (o la ausencia de uno)
espera. En Zephyr/nRF Connect, esa decisión se toma creando una **Build
Configuration** distinta por método — es tan simple como elegir de un
dropdown en la extensión, solo que no es un `#define` en `main.c`.

Los logs (`LOG_INF`/`LOG_ERR` de todos los módulos), en cambio, **sí** se
ven por dos vías a la vez sin tener que elegir nada (ver `prj.conf`): por
USB nativo (CDC-ACM) y por RTT. Usa la que corresponda a lo que tengas
conectado en cada momento.

## Método A (por defecto, corto plazo) — USB + RST, sin programador

Usa el bootloader UF2 que la placa trae de fábrica.

1. **Build Configuration**:
   - Board: `promicro_nrf52840/nrf52840/uf2`
   - Extra Devicetree overlay: `promicro_nrf52840.overlay` + `usb_console.overlay`
   - Extra Kconfig fragment: `promicro_nrf52840_uf2.conf`
2. **Antes de compilar el firmware completo, probar con Blinky**
   (`zephyr/samples/basic/blinky`, mismo board target) para confirmar que
   la placa responde bien a este board target. Es un paso de 5 minutos
   que evita perder tiempo si algo básico no calza en la unidad exacta.
   Si el LED no prende, no seguir con el firmware completo (ver "Si algo falla").
3. Compilar el proyecto completo con esa Build Configuration.
4. Entrar al bootloader: puente RST-GND dos veces rápido (<0.5 s). El LED
   hace un fundido (fade) — señal de que el bootloader está activo y
   aparece una unidad USB tipo pendrive.
5. Arrastrar `build/zephyr/zephyr.uf2` a esa unidad. La placa se
   reprograma sola y reinicia.
6. Logs: **Serial Terminal** de la extensión, apuntando al puerto
   COM/tty que aparece al conectar el cable USB (consola CDC-ACM).

### Prueba de banco: batería fija en 100 % (`test_batt100.conf`)

Para probar sin pack ni ADS1115 (fuente de banco, placa suelta): agregar **también** el fragmento
`test_batt100.conf` en *Extra Kconfig fragment* (además de `promicro_nrf52840_uf2.conf`). Cada lectura de
batería devuelve 8,4 V / 100 % sin encender P1.00 ni leer el ADS1115; el log lo avisa al arrancar
(«PRUEBA: batería FIJA en 100 %»). Con eso no hay alarma de batería baja ni Apagado Seguro: **nunca** grabarlo en
un equipo que se use con un paciente. Por línea de comandos:

    west build -b promicro_nrf52840/nrf52840/uf2 . -- -DDTC_OVERLAY_FILE="promicro_nrf52840.overlay;usb_console.overlay" \
      -DEXTRA_CONF_FILE="promicro_nrf52840_uf2.conf;test_batt100.conf"

## Método B (a futuro) — con programador SWD

Para usar una DK como programador externo, un J-Link o un CMSIS-DAP/ST-Link clone.

1. **Build Configuration**:
   - Board: `nrf52840dk/nrf52840`
   - Sin overlays ni fragmentos extra: `nrf52840dk_nrf52840.overlay` y
     `boards/nrf52840dk_nrf52840.conf` se detectan solos por el nombre del board.
2. Conectar las 4 líneas SWD (SWDIO, SWDCLK, GND, VTref/3.3V) al
   programador.
3. Botón **Flash** de la extensión — lo detecta automático.
4. Logs: **Serial Terminal** por el USB nativo de la DK (conector "nRF USB"; la consola es
   CDC-ACM, igual que en el Método A) o, además, **RTT Terminal** (requiere el programador
   conectado). La UART0 de la DK (VCOM del J-Link) queda deshabilitada porque sus pines
   P0.06 / P0.08 son el I2C del proyecto.

Este método sobreescribe el bootloader UF2 de fábrica (usa toda la flash
para la app); no es necesario si se programa por SWD. Para volver al
Método A hay que volver a flashear primero el bootloader Adafruit.

## Archivos de configuración de la build

| Archivo                         | Para qué                                                        |
|----------------------------------|-----------------------------------------------------------------|
| `prj.conf`                       | Configuración base de Zephyr (USB CDC-ACM + RTT activos a la vez) |
| `Kconfig`                        | Opciones propias: `HOLTER_ENABLE_NIBP` (y por defecto), `HOLTER_ENABLE_SD` (y por defecto); ambos son interruptores solo para bring-up sin hardware |
| `holter_common.dtsi`             | Devicetree común a los dos boards (pines, periféricos, GPIO); lo incluyen los dos overlays de board |
| `usb_console.overlay`            | Habilita el USB nativo en la Build Config del Método A          |
| `promicro_nrf52840.overlay`      | Lo propio del board Pro Micro (UART0 y SPI2 deshabilitados), SOLO Método A |
| `promicro_nrf52840_uf2.conf`     | Genera el `.uf2`, SOLO Build Config del Método A                |
| `banco.conf`                     | Firmware de BANCO (pruebas de hardware por etapas), en su propia carpeta `build_banco`; ver `banco/BANCO.md` |
| `VERIFICACION_FINAL.md`          | Paso 16: procedimiento de ensayo (RAM, VT-17/VT-09, Tabla XXXIV, VT-23) |
| `python/verify_session.py` / `energy_budget.py` | Evalúan una sesión de la SD contra VT-17 y recalculan el presupuesto de energía |
| `nrf52840dk_nrf52840.overlay`    | Lo propio de la DK (UART0 y QSPI deshabilitados, consola USB), Método B |
| `boards/nrf52840dk_nrf52840.conf`| Pila USB CDC-ACM de la DK, Método B (se detecta solo)           |

## Si algo falla

- **Blinky no prende el LED en `promicro_nrf52840`**: detalle de bring-up de la unidad
  específica (hay reportes de otros usuarios con el mismo clon). Anotar el comportamiento exacto
  antes de seguir.
- **Error de compilación de devicetree** (`promicro_nrf52840.overlay`): es una falla segura (no
  daña la placa); casi siempre es un pin que choca con algo que el board base ya define. El
  mensaje completo indica cuál.
- **El bootloader UF2 no aparece al hacer doble RST**: confirmar que el LED hace el fundido; si
  no, el bootloader puede estar dañado y hace falta un programador SWD (aunque sea prestado una
  vez) para recuperarlo vía OpenOCD, como último recurso.

## Política de documentación

Este proyecto documenta **únicamente el estado actual** del sistema. No se
mantienen archivos de historial, listas de cambios ni versiones (el código
está sujeto a modificación constante), y ningún comentario, README u overlay
describe cómo era algo antes ni remite a documentos externos de referencia.
La fuente de verdad es el propio código y, para pines y parámetros,
`app_config.h` y los overlays. Si algo cambia, se actualiza el comentario
correspondiente en el mismo lugar.

## PCB v2

El firmware corresponde a la PCB v2 (SuperMini en headers, módulos enchufables). Lo que asume de la placa:

| Función | Pin | En la placa |
|---|---|---|
| Botón SW1, pantalla y alarma manual (interfaz) | P1.01 | Pulsador a GND, sin resistencia (pull-up interno). Solo con el monitoreo iniciado: mantenido 2 s enciende el OLED (`ui_oled.c`); dos pulsaciones seguidas (la segunda empieza a menos de 1 s de la primera) levantan la alarma 0x06 «malestar del paciente» (`aux_io.c`) |
| Botón SW2 (interfaz) | P1.02 | **Sin uso** desde el 9 dic 2026: la placa de interfaz deja la línea en ~1,2 V y daba ruido. Desconectado (`UNUSED_PINS_LIST`); solo lo lee el firmware de banco |
| LED rojo, alarma manual (interfaz) | P1.06 | GPIO → 220 Ω → LED → GND, alta corriente. Encendido 10 s (lo que dura la pantalla de alarma) tras la alarma manual, con o sin ACK |
| LED azul, monitoreo (interfaz) | — | Cuelga de VCC (P0.13) con 1 kΩ: encendido mientras hay monitoreo. No lo maneja el firmware |
| Sin uso | P0.11, P1.07, P1.10 | No llegan a ningún componente: `unused_pins.c` los deja desconectados |
| RESET | P0.18 | Solo SW3 a GND, sin pull-up externo: usa el interno de 13 kΩ (`gpio-as-nreset` en `&uicr`) |
| Lead-off LO+ / LO− | P1.13 / P1.15 | Según el ruteo de la PCB hacia el módulo AD8232 |
| Bus I2C | P0.06 SDA / P0.08 SCL | Sin pull-ups en la placa: los traen los módulos (RTC, OLED, ADS1115). ADDR del ADS1115 a GND (0x48) |
| microSD | P0.22 / P0.17 / P0.20 / P0.24 | Módulo: GND, MISO, CLK, MOSI, CS, 3V3 |
| AD8232 | — | Siempre alimentado desde su riel analógico +3.3VA_ECG (LDO MCP1700 + Q12), no desde VCC. En Reposo no se lee |
| Riel P0.09 | P0.09 | +BATT (Q4) al boost de 6 V (bomba, J19) y, en paralelo, al buck de 3 V (válvula, J21) **y** sensor de presión con su amplificador AC (Q10) |

Como el sensor de presión cuelga del riel, cada ciclo enciende el riel al empezar el auto-cero (bomba y válvula a
duty 0) y lo apaga después de verificar el vaciado. El IMU no está implementado (ver `imu.h`).

## Bus I2C

`i2c0` (P0.06 SDA / P0.08 SCL) es compartido por el OLED (0x3C), el RTC DS3231 (0x68)
y el ADC externo de batería (0x48). Todo acceso pasa por `i2c_bus.c` (OLED > RTC > ADC).
Del DS3231 solo se usan SDA/SCL: el pin INT/SQW **no se usa** (no se conecta ni se configura
ningún GPIO para él), por eso el RTC se accede por I2C directo (`rtc_time.c`) y no con el
driver RTC de Zephyr, que exige `isw-gpios`.
Pines vigentes: botón SW1 (pantalla) **P1.01**, buzzer pasivo **P1.04** (PWM1), **VCC conmutado P0.13**, divisor de batería
(y VDD del ADS1115 si la placa lo conmuta) **P1.00**, SPI de la microSD **P0.17/P0.20/P0.22/P0.24** y
LED rojo **P1.06** (ver «PCB v2»), y **P0.11/P1.02/P1.07/P1.10 sin uso** (desconectados; P1.02 es SW2, que ya no se usa). Sección de presión (activa por defecto, ver abajo):
bomba PWM **P1.11**, válvula PWM **P0.10** y habilitación del riel de actuadores **P0.09**. Tabla completa en
`holter_common.dtsi` (referencia rápida en `app_config.h`). ADC externo: **TI ADS1115**.

## Buzzer (pasivo, PWM)

El buzzer es **pasivo** (sin oscilador interno): no suena con un nivel DC, hay que entregarle el tono.
Va en **P1.04** a través de un transistor de conmutación con diodo flyback, manejado por el
periférico **PWM1 canal 0** (`&pwm1`, independiente de los PWM del NIBP: `&pwm0` bomba y `&pwm2` válvula).

| Parámetro | Valor | Definición |
|---|---|---|
| Señal en P1.04 durante la alarma | Onda **cuadrada** | `ui_oled.c` |
| Frecuencia | **1200 Hz** (periodo 833 333 ns) | `BUZZER_FREQ_HZ` |
| Ciclo de trabajo | **50 %** | `BUZZER_DUTY_PCT` |
| Duración | **2 s** (tono continuo, sin patrones) | `BUZZER_BEEP_MS` |
| Reposo | PWM detenido, salida en nivel bajo | — |

Se activa una vez por alarma nueva y al entrar en Falla (`ui_oled_notify_alarm()` / `ui_oled_show_fault()`).
El nodo `buzzer` (alias `buzzer0`, `pwm-leds` con `pwms = <&pwm1 0 PWM_HZ(1200) ...>`) está en ambos
overlays de la placa; su periodo debe coincidir con `BUZZER_FREQ_HZ`. Requiere `CONFIG_PWM=y` (ya en `prj.conf`).
Recomendación de hardware: resistencia de pull-down en la base del transistor para que P1.04 no quede flotante
si el pin se desconecta (estado `sleep`).

## Muestreo por PPI + EasyDMA

El SAADC lo maneja `saadc_stream.c` (registros directos; `&adc` queda `disabled`, sin `CONFIG_ADC`).
Requiere `CONFIG_NRFX_GPPI=y` (ya en `prj.conf`; en NCS 3.4 / nrfx 4.x el driver `nrfx_ppi` fue eliminado y se usa `nrfx_gppi_conn_alloc/enable`).
La resolución del ADC es de 14 bits (código ECG 0-16383).

## Protección por hardware de la presión (COMP + PPI + GPIOTE) y temporizador de 180 s

Con `CONFIG_HOLTER_ENABLE_NIBP=y`, `nibp_hw.c` arma (una vez por ciclo, antes de sellar/inflar) un segundo
canal PPI, independiente de `saadc_stream.c`: el comparador analógico (COMP) del nRF52840, mirando
P0.02/AIN0 (la misma entrada que la ruta DC del SAADC), encadena su `EVENTS_UP` por PPI a una tarea **CLR**
del canal GPIOTE `NIBP_COMP_GPIOTE_CH` (app_config.h) sobre P0.09: el corte del riel de actuadores no pasa
por la CPU. En paralelo se arma un `k_timer` de `NIBP_CUFF_MAX_PRESSURIZED_MS` (180 s) cuyo callback solo
ejecuta `nibp_hw_cut()` (acceso directo a registros, sin drivers ni mutex). La ISR del COMP (`COMP_LPCOMP_IRQn`,
`NIBP_COMP_IRQ_PRIO`) y el callback del timer solo dejan un flag atómico; el hilo NIBP lo recoge con
`nibp_hw_cut_pending()` en cada vuelta de sus lazos (<= 20 ms) y completa la alarma/registro con
`nibp_abort()` (nibp_control.c). Los umbrales `NIBP_COMP_THUP`/`NIBP_COMP_THDOWN` son PLACEHOLDERS: se
calibran por placa con el procedimiento de banco del plan (comparar contra el manómetro, ajustar hasta que
el corte real caiga en `NIBP_HW_CUT_MMHG`). TODO-CONFIRM: los nombres exactos de los símbolos de
`hal/nrf_comp.h`/`hal/nrf_gpiote.h` usados en `nibp_hw.c` contra el SDK/NCS fijado del proyecto, y que el
canal GPIOTE reservado (`NIBP_COMP_GPIOTE_CH`) no choque con el usado por el driver GPIO de Zephyr para las
interrupciones de lead-off/botón.

## Inicio y parada del monitoreo, y alimentación conmutada (VCC)

El Holter **nace en Reposo con VCC apagado** (P0.13 en bajo, primera acción de `main()`): el OLED, el
DS3231, el ADS1115 y la microSD no tienen alimentación (el AD8232 sí, desde su propio riel, pero no se lee), el bus I2C y el SPI están suspendidos por PM de
dispositivo (`CONFIG_PM_DEVICE=y`) con sus pines desconectados, y no se mide batería (`battery_pct = 0xFF`).
BLE sigue activo y `Slow_Telemetry` sale a 1 Hz con batería `0xFF`, FC 0 y banderas en 0. Solo `session.c`
enciende y apaga VCC. Cualquier reinicio (watchdog, fallo, corte) deja al Holter en Reposo: **no se reanuda
ninguna sesión**; si la sesión anterior no cerró ordenadamente se informa con el bit `SF_INTERRUPTED`
(Slow_Telemetry[19], bit 5) hasta el siguiente inicio.

`Session_Control` (BLE): stop = 1 byte `00`; start = 8 bytes `01 | año u16 | mes | día | hora | min | seg` (hora
local del navegador); borrar la microSD = 1 byte `02` (solo en Reposo: el hilo de sesión enciende VCC, el hilo de la
SD monta, borra los `.BIN` de la raíz y desmonta, y se apaga VCC; avance y resultado en Slow_Telemetry[31-33], ver
`ble_gatt.h`). Errores ATT: `0x0D` longitud (≠ 1 y ≠ 8, o start de 1 byte), `0x13` acción desconocida
u hora inválida, `0x81` batería crítica (última lectura de menos de 10 min ≤ 5 %), `0x82` ocupado. La hora
viaja dentro de `Session_Control` (no hay característica aparte). El inicio responde de inmediato; la secuencia
corre en el hilo de sesión:

| t           | Paso |
|-------------|------|
| 0           | `Session_Control start` aceptado; se marca la sesión como "en curso" en NVS |
| +5 ms       | VCC ON |
| +305 ms     | I2C activo, alarmas vaciadas, estabilización del ECG abierta |
| +≤ 500 ms   | batería medida (`START_BATT_REQUEST_TIMEOUT_MS`): si da ≤ 5 % el inicio se cancela (VCC OFF, `Slow_Telemetry[42]` = batería crítica); sin lectura se inicia igual |
| enseguida   | lead-off habilitado y adquisición ECG (empieza `ECG_SETTLE_MS`); hora escrita y verificada en el DS3231 (si falla: la sesión sigue con la hora recibida y las tramas de la SD llevan "hora inválida") |
| después     | OLED reinicializado con "Monitoreo iniciado" + hora (8 s), luego pantalla normal (5 s) y se apaga |
| en paralelo | la SD monta y abre su archivo (hasta ~1.5 s; los bloques de ECG esperan en la cola de 4.8 s); `Slow_Telemetry` inmediata |
| +2 s desde la adquisición | fin de la estabilización (`ECG_SETTLE_MS`): se habilitan las alarmas 0x10 y 0x12 y se reevalúa el lead-off |

Parada y Apagado Seguro (batería crítica; terminal): ECG detenido → SD cerrada y desmontada → OLED apagado
(en Apagado Seguro, tras `SHUTDOWN_SCREEN_MS`) → lead-off apagado y alarmas vaciadas → I2C suspendido → VCC OFF.
Los tiempos están en `app_config.h` (varios marcados `TODO-CONFIRM`).

**Pendientes de verificación en banco** (no se pueden comprobar sin el hardware ni el compilador de Zephyr):
estado de P0.13 tras un reset y tras un watchdog, y corriente con VCC apagado; tiempo real de arranque del
DS3231 (sin pila) y del AD8232; que el SSD1306 levante en cada inicio (`ui_oled.c` reinicializa llamando a
`display_dev->ops.init()`, porque la acción PM RESUME del driver solo reenvía "display on"; si tu versión
de Zephyr no expone `ops.init`, hay que mandar la secuencia de init con comandos propios); que la microSD se
reinicialice tras cortar VCC (`fs_unmount` + `DISK_IOCTL_CTRL_DEINIT` + `disk_access_init`); y el consumo de
RAM con la SD activa (cola de 24 elementos de 112 B).

## Registro en la SD: presión y eventos

El hilo SD (`storage_sd.c`) es el único dueño del archivo; los demás módulos le entregan datos por funciones
tipadas (`storage_put_ecg`, `storage_put_pressure`, `storage_put_pressure_end`, `storage_put_event`) y la sesión
lo abre y cierra con `storage_open` / `storage_close`. El formato está en `sd_format.h` y lo lee `python/read_holter.py`.

**Presión.** El hilo NIBP entrega grupos de 10 pares DC/AC de 50 Hz (200 ms) con su `idx0` en unidades de 250 Hz. El
hilo SD acumula hasta 12 grupos (120 pares, 2.4 s) en una trama de 512 B. La trama se escribe antes, con su `n`, en
tres casos: la marca de fin de ciclo (`storage_put_pressure_end`, que viaja por la misma cola y llega después de todos
los grupos), un salto de índice, o `SD_PARTIAL_FLUSH_MS` sin datos nuevos. Un salto de índice dentro de un ciclo marca
la trama siguiente con la bandera de hueco; el comienzo de un ciclo nuevo no la lleva.

**Catálogo de eventos (tipo 4).** Registros de 12 B: hora, tipo, código y tres `i16`. Los críticos (alarma, ACK,
resultado NIBP, falla, aborto, suceso de la SD) se escriben y sincronizan al instante; el resto se agrupa hasta 5 s.
Tipos: alarma, ACK, resultado NIBP, reinicio, lectura inválida, aborto (motivo, fase, presión y tiempo), falla
confirmada, salud del sensor, métricas del ciclo (2 registros), inicio y fin de ciclo, ciclo omitido (estado, batería,
SAADC), lectura de batería, cambio de estado, suceso de la SD y suceso de la sesión (sesión anterior interrumpida).
Códigos y significado de cada valor: `sd_format.h`. Magnitudes con decimales viajan multiplicadas por 10 o 100;
`-32768` es «no medida».

**Trama de cierre (tipo 5).** Además de la hora, el motivo y los totales: lecturas de presión válidas y totales de día y
de noche, ciclos omitidos por guarda y por tiempo, abortados (total, por cada falla del detector y de seguridad),
reintentos, bloques de ECG y de presión perdidos, eventos perdidos, tensión mínima del pack y esperas agotadas del SAADC.

**Pruebas en el PC.** `make -C tests` corre todo (algo, sched, health, sdthread, sdinstr, instr, ecg, golden y auxio); `make -C tests auxio` prueba la alarma manual (`aux_io.c` REAL: mantener 1 s, LED 10 s sin esperar el ACK, nada en Reposo); `make -C tests ecg` compila el `ecg_analysis.c` REAL con el Zephyr simulado y le da ECG sintético (calidad por ruido, ramas de filtrado, contador de Fast_Telemetry; `make -C tests sweep` imprime el barrido de `spk/nrm` contra ruido); `make -C tests sdthread` ejecuta el hilo SD con un Zephyr simulado (`tests/zephyr_stub/`), escribe
un archivo de sesión, lo relee trama por trama (sync, CRC, tipos, tamaños, banderas, catálogo y cierre) y corre
`read_holter.py` sobre él.

## Procesamiento del ECG

Cada muestra (250 Hz) pasa por esta cadena (parámetros en `app_config.h`, sección 7; código en
`filters.c` y `ecg_analysis.c`) antes del detector de onda R. Antes de la cadena hay una etapa de
**integridad de la señal**: electrodo suelto (`electrode_status != 0`), muestra saturada en los
rieles del ADC o un salto entre muestras mayor que `ECG_STEP_BLANK_MV` (1 V en el pin, p. ej. al
reconectar un electrodo) reinician filtros, detector y FC; el análisis se bloquea mientras haya
electrodo suelto o saturación y reaprende al volver.

1. **Notch de red eléctrica**, 2 biquads en cascada a **50 y 100 Hz** (`ECG_NOTCH_F0_HZ`,
   `ECG_NOTCH_SECTIONS`, `ECG_NOTCH_Q` = 4). El armónico de 100 Hz y los de 150-350 Hz que se pliegan a
   50/100 Hz al muestrear a 250 Hz quedan cubiertos. Q bajo = notch ancho, para tolerar la deriva
   de la tasa de muestreo cuando no hay HFXO (aviso `no se pudo pedir HFXO`).
2. **Pasaaltos Butterworth de 2º orden a 7 Hz** (`ECG_HP_CUTOFF_HZ`): línea base y DC.
3. **FIR pasabajos de 50 coeficientes** (orden 49, ventana de Hamming, corte de diseño 25 Hz;
   `ECG_FIR_LP_TAPS`, `ECG_FIR_LP_CUTOFF_HZ`). Las 50 muestras se usan solo para el pasabajos. Fase
   lineal: retardo de grupo de 24.5 muestras = **98 ms** (el ECG del dashboard y la detección de R
   llegan ~0.1 s más tarde; la FC no cambia). Atenuación: ~-3 dB a 23 Hz, > 60 dB desde 40 Hz.

Al iniciar cada sesión el estado de las tres etapas se lleva al régimen permanente de la primera
muestra (sin transitorio de arranque). El IIR de 1er orden de `filters.c` queda solo para la ruta AC
del NIBP.

**Detector de onda R y FC.** Derivada |x[n]-x[n-1]| con umbral = max(piso, 8 x ruido entre latidos,
0.4 x pico medio de derivada de los QRS previos); tras cruzar, una ventana de 80 ms captura el
**pico** real del QRS y con él se actualiza el pico medio (ver `detect_r_wave`). Los primeros 2 s de
cada sesión solo aprenden (sin detecciones). La FC es la **mediana de los últimos 5 R-R**; un R-R
fuera de 0.6-1.6 x la mediana se descarta; y taquicardia/bradicardia se levantan solo tras
una cuenta de latidos consecutivos más allá del umbral, que equivale a un tiempo: N = segundos × umbral / 60 (mínimo 3), es decir 60 latidos de taquicardia (30 s a 120 lpm) y 7 de bradicardia (10 s a 40 lpm) con los umbrales por defecto, y se recalcula si el cuidador cambia el umbral. Parámetros en `app_config.h`
(`ECG_R_*`, `ECG_HR_*`, `ECG_RR_*`). Consecuencia: la FC aparece ~3-5 s después de iniciar la sesión; las alarmas de FC tardan el tiempo de persistencia (10-30 s) además de eso.

**FC vigente.** `heart_rate_bpm = 0` significa "sin FC" (OLED "--"). La FC se pone en 0, y las
alarmas de taquicardia/bradicardia se dan por terminadas, al iniciar y al detener la sesión, con
electrodo suelto, saturación, un salto brusco de la señal y tras `ECG_HR_STALE_MS` (6 s) sin
latidos. No existe alarma de pausa / asistolia: es un pendiente (requiere un código de alarma
nuevo acordado con el Nodo).

**Dos ramas de filtrado.** La cadena de arriba (notch + 7 Hz + FIR 25 Hz, banda ~7-24 Hz) es la rama de
**detección**: alimenta el detector de R, la FC y la calidad de señal, y deforma las ondas P y T y el
segmento ST. Lo que se grafica en el dashboard sale de una segunda rama de **telemetría**: pasaaltos de
2º orden a 0.5 Hz (`ECG_DISP_HP_CUTOFF_HZ`, sobre la señal sin su nivel inicial) + FIR de Hamming de 50
coeficientes a 40 Hz (`ECG_DISP_FIR_*`), la banda de 0.5-40 Hz que fija el informe. Medido con la
cadena real: 0 dB de 1 a 25 Hz, -6 dB a 40 Hz, -52 dB a 50 Hz; la onda T conserva ~0.34 de la R (la
rama de detección la deja en 0.01). La salida queda centrada en 0; para Fast_Telemetry (uint16) se le
suma media escala (`ECG_TELEMETRY_OFFSET_CODE` = 8192), por lo que el dashboard del Nodo debe
interpretar el ECG en 0-16383 con la línea de base en 8192. A la SD (si está activa) va siempre el
código ADC crudo, así que el análisis offline no depende de ninguna rama.

**Calidad de señal (alarma 0x12 por ruido).** Se usa el cociente `spk/nrm` del propio detector (pico medio de derivada de los QRS
sobre el nivel de |derivada| entre latidos): bajo `ECG_Q_SNR_MIN` (6) ningún QRS sobresale del ruido. El
cociente no depende de la ganancia (amplitudes de R de 600 a 5000 códigos dan la misma frontera) y la
FC deja de ser confiable justo ahí. Un acumulador con fuga (+1 ruidoso / -1 sano) sube la alarma a los
`ECG_Q_NOISE_WINDOW_S` (10 s netos: criterio conservador, solo ruido que dura) y la retira tras
`ECG_Q_CLEAR_S` (3 s) sanos; la saturación sostenida y los saltos bruscos cuentan como ruidosos durante
`ECG_Q_HOLD_MS` porque reinician el detector y el cociente no llega a medirse. **No se juzga la calidad**
con el electrodo suelto (tiene su alarma 0x10) ni durante `ECG_Q_LEAD_GRACE_MS` (3 s) tras reconectarlo o
al iniciar, mientras la salida del AD8232 vuelve al centro. **El umbral de 6 sale de simulación sintética:
ajustarlo con VT-01..05.**

**Saturación del ADC.** Zona de saturación: a menos de `ECG_SAT_MARGIN_MV` (150 mV) de cada riel, con el
riel superior en el código máximo alcanzable con el VDD real (`ADC_VDD_MV`, 3300 -> ~15018); el margen es
amplio porque la salida del AD8232 no llega al riel. Solo cuenta como saturación si dura `ECG_SAT_BLANK_MS`
(100 ms) seguidos: el pico de un QRS alto puede tocar el tope 10-30 ms en cada latido, y contarlo
reiniciaría el detector en cada latido (FC en 0 y 0x12 falsa). La
alarma sube a los 500 ms (ECG-5) y nunca con el electrodo suelto. **Confirmar con una captura cruda** dónde
satura de verdad la salida del AD8232 (VT-04) y ajustar `ECG_SAT_MARGIN_MV`.
Verificación de hardware: aplicar ~1.65 V estables a AIN7; el código crudo debe ser ~7500.

## Alarmas

- Cada vez que la condición pasa de normal a alarma se levanta la alarma **una vez** (buzzer, OLED,
  registro en SD y BLE), **siempre y con independencia del ACK**: si el Nodo no confirmó el evento
  anterior y la condición vuelve a normalidad y reaparece, se notifica de nuevo.
- El aviso local (buzzer + OLED) sale primero; la notificación BLE la envía un trabajo de la
  workqueue del sistema (con reintentos si no hay buffer ATT), de modo que un enlace atascado
  nunca bloquea al hilo que detectó la alarma (Análisis, servicio I2C, lead-off).
- Umbrales (`Threshold_Setup`, 5 bytes; otra longitud → ATT `0x0D`): seis umbrales **enteros** con
  rango (taquicardia 60-250 lpm [120], bradicardia 20-100 [40], PAS alta 80-250 [180], PAD alta 30-150
  [110], PAS baja 40-120 [90], batería baja 5-50 % [15]), con bradicardia < taquicardia y PAS baja < PAS
  alta; lo inválido → ATT `0x13`. Los valores leídos de flash pasan por las mismas validaciones (si no,
  valores por defecto). NVS guarda una versión de esquema: si no coincide, los umbrales guardados se
  ignoran y se borran.
- `0x04` es **PAD alta**, `0x05` PAS baja (hipotensión, solo con NIBP activo), `0x16` manga presurizada
  > 180 s (control NIBP) y `0x17` falla de SD (técnica; levanta el bit `0x20` de `fault_flags`).
- Durante `ECG_SETTLE_MS` tras el inicio no se levantan `0x10` ni `0x12`; si la condición sigue al cerrar la
  ventana se levanta entonces. Al iniciar y al detener el monitoreo se vacían las alarmas (salvo `0x15`).
- Mientras la condición se mantiene no se repite la notificación.
- El ACK solo quita la alarma de la lista de pendientes de reenvío (al suscribirse el central a Alarms, MON-5) y queda
  registrado en la SD con el timestamp del MCU (el Nodo no envía timestamp).
- Histéresis de valor: FC ±5 bpm (`ALARM_HYST_HR_BPM`) y PAS/PAD 5 mmHg (`ALARM_HYST_BP_MMHG`); la
  alarma se da por terminada solo al volver al lado sano más ese margen.

## Batería

Divisor resistivo **3,0** (9,0 V de pack -> 3,0 V en el ADS1115) y calibración de 2 puntos
(`BATTERY_CAL_P1/P2_REF_V` y `_MEAS_V` en `app_config.h`: ganancia y offset se calculan solos; P1 y P2 a 1 V o
más, o P1 = 0/0 para calibrar solo la ganancia). PCB v2 calibrada el 9 dic 2026: solo ganancia, 1,0194 (crudo 7,990 V
-> real 8,145 V). El porcentaje sale de una **LUT de 10 puntos** (6,0 V = 0 %, 8,4 V = 100 %, interpolación
lineal; `batt_lut[]` en `battery_monitor.c`, a reemplazar por la curva medida). El Apagado Seguro se
dispara cuando el pack calibrado cae **por debajo de 6,0 V** (3 lecturas consecutivas de confirmación); el
rango de plausibilidad es 4,0-9,0 V. Alarma de batería baja (0x11): se levanta con carga <= umbral (15 % por
defecto, configurable) y se limpia con carga >= umbral + 5 (histéresis). La batería se mide con el
monitoreo iniciado (lectura inmediata al iniciar y luego cada 10 min) y bajo demanda con
`battery_monitor_request_now(timeout)`.

## Almacenamiento en microSD

**Activo por defecto** (`CONFIG_HOLTER_ENABLE_SD=y`; con `n` no hay hilo ni sistema de archivos y los pines SPI
quedan desconectados). Un archivo por sesión, `/SD:/YYMMDDnn.BIN` (8.3, `nn` = 01..99), en una tarjeta FAT12/16/32
ya formateada: el firmware no formatea. El formato está documentado en `sd_format.h` (C puro) y lo lee
`python/read_holter.py` (valida CRC, huecos, banderas y cierre; exporta el ECG a CSV).

- Tramas de 512 B: `0xA5 | tipo/banderas | t_unix | idx | payload 500 B | CRC-16`. Tipos: 1 encabezado
  (dispositivo, sesión, hora y su fuente, fs, bits, µV por código, umbrales, firmware, batería, espacio libre),
  2 ECG (250 muestras **crudas** u16, `0xFFFF` = sin dato), 3 presión, 4 eventos (alarma, ACK, resultado NIBP),
  5 cierre (totales y pérdidas) y 6 IMU (reservado). El `idx` lo pone el productor: un salto mide lo que faltó.
- Un bloque de 50 muestras viaja por la cola (24 bloques = 4.8 s); un evento se escribe y sincroniza al
  instante; el resto se sincroniza cada 5 s (un corte súbito pierde ≤ ~6 s). El archivo puede no tener cierre.
- Si la tarjeta falta o falla durante la sesión: el monitoreo sigue, `Slow_Telemetry` marca error de SD, se
  levanta la alarma técnica `0x17` y se intenta reabrir cada 30 s (`SD_RETRY_MS`) con un archivo nuevo (con su encabezado).
- El watchdog exige el checkpoint del hilo de almacenamiento siempre que la SD esté activa (también en Reposo).
  Un hilo SD colgado durante una sesión no reinicia el Holter: levanta `0x17` y el monitoreo sigue; fuera de
  sesión, el WDT lo reinicia tras `WATCHDOG_STORAGE_IDLE_STALE_MS` (15 s).

## Configuración de producción: presión y SD activas (paso 15)

`CONFIG_HOLTER_ENABLE_NIBP` y `CONFIG_HOLTER_ENABLE_SD` son `y` por defecto: **no hay overlays ni fragmentos
opcionales que agregar**. Todo está en la configuración base:

- `holter_common.dtsi`: `&pwm0` (bomba P1.11) y `&pwm2` (válvula P0.10) con sus estados `default`/`sleep`, el
  nodo `nibp_rail_en` (P0.09, alias `nibp_rail_en`), `nfct-pins-as-gpios` y `gpio-as-nreset` en `&uicr` y la SD
  (`&spi1`, `sdhc0`).
- `prj.conf`: `CONFIG_PWM`, `CONFIG_PM_DEVICE` (cubre `pwm0`, `pwm2`, `i2c0` y `spi1`), `CONFIG_FS_FATFS_LFN=n` y `CONFIG_POLL=y`.
- `unused_pins`: con las dos secciones activas P0.09, P0.10, P1.11 y los pines SPI de la SD **no** se desconectan
  (los manejan `nibp_hw.c` y `storage_sd.c`). Solo se desconectan P0.11, P1.07 y P1.10.
- Build de producción (Pro Micro): `west build -b promicro_nrf52840/nrf52840/uf2 . -- -DDTC_OVERLAY_FILE="promicro_nrf52840.overlay;usb_console.overlay" -DEXTRA_CONF_FILE=promicro_nrf52840_uf2.conf`.

Para hacer bring-up **sin** el hardware de presión o sin tarjeta, agregar `-DCONFIG_HOLTER_ENABLE_NIBP=n` y/o
`-DCONFIG_HOLTER_ENABLE_SD=n`: el código compila el stub correspondiente y `unused_pins.c` desconecta esos pines.

## Sección de presión

La lógica completa (inflado, desinflado, PAM/PAS/PAD, cortes de sobrepresión) está en `nibp_control.c`, apoyada en
`nibp_hw.c` (riel, PWM0 de la bomba, PWM2 de la válvula, corte), `nibp_algo.c`, `nibp_sched.c` y `nibp_health.c`.

### Planificación de las mediciones (paso 10)

Con la sección activa, el hilo NIBP no espera un periodo relativo: sigue el **calendario del RTC** (`nibp_sched.c`,
C puro con pruebas en el PC en `tests/test_nibp_sched.c`). Día 07:00-22:30 cada 30 min (32 slots) y noche 23:00-06:00 cada
60 min (8 slots) = 40/día. A los 60 s de iniciar la sesión corre una medición de arranque (prueba funcional; no
ocupa un slot). Antes de cada ciclo se exige estado Adquisición ECG y una lectura de batería de ≤ 60 s con el pack
≥ `NIBP_MIN_PACK_V` (6,3 V); si no, el slot se omite y queda en el log (más 0x11 si fue por tensión). Una lectura
inválida se reintenta **una vez** a los 2 min, solo de día. Un slot que se detecta con más de `NIBP_SLOT_LATE_MAX_S`
de atraso se omite (nunca se acumulan ni se ejecutan en ráfaga). Sin hora programada se usa un periodo fijo de
`NIBP_UNSYNCED_PERIOD_MIN` desde el inicio. Las constantes están en `app_config.h`; los contadores de ciclos
válidos/totales salen de `nibp_control_get_stats()`.

El riel de actuadores (P0.09, alias `nibp_rail_en`: boost de 6 V de la bomba y, en paralelo, buck de 3 V de la
válvula, los dos desde +BATT, y el sensor de presión con su amplificador AC) lo maneja `nibp_hw.c`: `nibp_hw_safe_init()` lo deja en bajo
(junto con bomba y válvula) al inicio de `main()`. Cada ciclo lo enciende al empezar el auto-cero (el sensor necesita
energía; bomba y válvula a duty 0) y lo apaga después de verificar el vaciado o ante cualquier abort/parada; durante
el vaciado siguen armados el corte por hardware y el temporizador de 180 s. Al apagarse el riel, la válvula se abre
sola. `nfct-pins-as-gpios` y `gpio-as-nreset` (UICR) los aplica SystemInit en el arranque si hace falta (escribe el
UICR y reinicia una vez), también con el firmware cargado por UF2.
Quedan por verificar con el hardware real: la calibración de presión contra un manómetro de referencia
(`CALIBRACION_PRESION.md`), el corte a 180 s (`ALM 0x16`), la hipotensión (`0x05`) y el volcado de presión a la SD.

## Enlace BLE con el Nodo: coexistencia WiFi/BLE

El Nodo (ESP32-WROOM-32) tiene UN solo radio de 2.4 GHz compartido entre su
Access Point WiFi (WebSocket a 5 Hz hacia el dashboard) y el cliente BLE. Bajo
carga simultánea, el WiFi puede ocupar el radio varios intervalos de conexión
seguidos y el BLE termina en "supervision timeout" (desconexión y reconexión
continuas). Por eso el enlace se configura de forma explícita y coherente en
ambos extremos:

| Parámetro                    | Valor              | Dónde                                                        |
|------------------------------|--------------------|--------------------------------------------------------------|
| Intervalo de conexión        | 30-50 ms           | `BLE_CONN_*` (`app_config.h`), `CONFIG_BT_PERIPHERAL_PREF_*` (`prj.conf`), `BLE_CONN_*` (`Nodo/src/ble_client.cpp`) |
| Latencia del periférico      | 0                  | idem                                                         |
| Supervision timeout          | 4 s                | idem                                                         |
| ATT_MTU mínimo Fast_Telemetry| 105 (102 B + 3 B)  | `BLE_FAST_TEL_MIN_ATT_MTU` (`app_config.h`), `BLE_MIN_NOTIFY_MTU` (Nodo) |

- **MTU:** el Holter no notifica Fast_Telemetry hasta que el MTU negociado
  alcanza 105 (con el MTU por defecto de 23 B el paquete de 102 B se truncaría). Fast_Telemetry
  son 100 B de ECG (50 muestras u16 LE) + 2 B de contador de paquete u16 LE al final: el Nodo detecta
  paquetes perdidos por el salto del contador (y el Holter lo adelanta cuando descarta un buffer del
  SAADC). El Nodo acepta también paquetes de 100 B de un firmware anterior.
  El Nodo espera ese MTU antes de suscribirse y, si no llega en 3 s, reintenta
  la conexión.
- **Si se cambia un valor**, cambiarlo en los tres lugares de la tabla.
- **Prueba de diagnóstico:** apagar el AP WiFi del Nodo (o dejar el dashboard sin
  clientes; con 0 clientes el Nodo ya no transmite por WebSocket) y verificar que
  el BLE se mantiene estable varios minutos.

---

## Diagnóstico por puerto serial (pruebas de señal, memoria, CPU y BLE)

Herramienta de PRUEBA (no para sesiones reales). Es el único diagnóstico del firmware.

1. Agregar a la Build Configuration el fragmento **`diag.conf`** (activa `CONFIG_HOLTER_DIAG`, fija
   `CONFIG_LOG_PRINTK=n`, desactiva el backend UART del logger y activa las estadísticas de hilos,
   heap, pools de `net_buf`, PHY y longitud de datos).
2. Abrir el COM con `python/log_serial.py` (guarda cada línea tal cual, con la hora del PC;
   ENTER inserta un marcador; reabre el puerto si el USB se reconecta).
3. Formato de cada línea: ver `diag.h`; el módulo repite las cabeceras `#COLS`/`#BOOT` cada 60 s
   y al iniciar cada sesión de ECG.

Todo `LOG_*` del firmware sale por el mismo COM como `E,up_ms,log,<nivel> <módulo>: <texto>`
(backend de log propio en `diag.c`). RTT sigue activo.

---

## Build de prueba: validación cuantitativa (`holter_test.conf`)

Para la sesión de validación de `PROTOCOLO_VALIDACION.md` (SNR del ECG, presión, RAM, latencia de la SD y BLE).
**No es para pacientes**: el OLED muestra «MODO PRUEBA» (o «ALM 0xNN PRB» con una alarma).

- **Compilar** en una carpeta aparte, para no pisar el build normal (en la extensión de VS Code: una segunda
  *Build Configuration* con el fragmento extra `holter_test.conf`):

      west build -d build_test -b promicro_nrf52840/nrf52840/uf2 . -- \
        -DDTC_OVERLAY_FILE="promicro_nrf52840.overlay;usb_console.overlay" \
        -DEXTRA_CONF_FILE="promicro_nrf52840_uf2.conf;holter_test.conf"

- **Qué cambia** (todo bajo `CONFIG_HOLTER_TEST`; sin el fragmento no queda nada en el firmware):
  - `test_instr.c` graba en el .BIN, cada 10 s, el evento 18 (`sd_format.h`). **code 0**: latencia de escritura de
    la SD (máx, media y tramas de la ventana); la latencia de una trama va desde que se encoló el bloque que la
    completó hasta que `fs_write` terminó (`storage_sd.c`). **code 1**: RAM ocupada pico (estática − pila nunca usada −
    pila de interrupciones nunca usada − heap nunca usado). Al iniciar cada sesión graba **code 2**, la marca del build
    de prueba.
  - El planificador de presión usa un periodo fijo de 330 s desde el inicio (`HOLTER_TEST_NIBP_PERIOD_S`) y **sin
    reintentar lecturas inválidas**: mediciones a los 1:00, 5:30 y 11:00 (sesión de 15 min). Un ciclo omitido por una
    falla pasajera (lectura de batería) se reintenta una vez a los 30 s.
- **Volver a lo normal:** flashear el `zephyr.uf2` del build normal (`build`).
- **Cómo saber cuál es cada build (antes de flashear):**
  - el build de prueba imprime en la salida de la compilación `WARNING: BUILD DE PRUEBA (CONFIG_HOLTER_TEST=y ...)`;
    el normal no imprime nada de eso;
  - en la carpeta del build, `zephyr/.config` dice `CONFIG_HOLTER_TEST=y` (prueba) o `# CONFIG_HOLTER_TEST is not
    set` (normal);
  - en el equipo, al Iniciar: «MODO PRUEBA / iniciado» (prueba) o «Monitoreo iniciado» (normal).
- **Ojo con la carpeta del build:** Zephyr recuerda `EXTRA_CONF_FILE` dentro de cada carpeta. Si una carpeta se
  compiló alguna vez con `holter_test.conf`, volver a compilarla sin pasarlo NO lo quita. Por eso cada firmware tiene
  su carpeta (`build` y `build_test`); si se reutiliza una, compilar con *pristine* (`west build -p always ...` o
  «Pristine Build» en VS Code).
- **Pruebas en el PC:** `make -C tests sched sdinstr instr` (planificador con 330 s, latencia del hilo SD con reloj
  simulado y cálculos de RAM/latencia). Análisis de la sesión: `python/validacion/` (ver su `README.md`).

---

## Firmware de banco: pruebas de hardware por etapas (`banco.conf`)

Firmware aparte para probar el hardware etapa por etapa desde un dashboard del Nodo (env `banco`). No es de monitoreo
y **no es para pacientes**: no hay sesión, alarmas ni Apagado Seguro, y una falla detectada es solo un indicador. Se
compila con el fragmento extra `banco.conf` en su propia carpeta (`build_banco`) y se anuncia como `Holter-BANCO`.
Código, uso, protocolo y fases: `banco/BANCO.md`. Sin `banco.conf` no se compila nada de `banco/`.
