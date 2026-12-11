#ifndef APP_CONFIG_H_
#define APP_CONFIG_H_

/* ============================================================================
 *  app_config.h — CONFIGURACIÓN GLOBAL DEL HOLTER (IEE2913 Grupo 2)
 * ============================================================================
 *
 *  Este archivo reúne, en un solo lugar, todo lo que alguien necesita mirar
 *  o tocar para entender/ajustar el sistema sin bucear por cada .c:
 *
 *    1) MAPA DE PINOUT (referencia rápida en C, en comentarios) — el pinout
 *       REAL y autoritativo vive en holter_common.dtsi
 *       (devicetree); acá solo se refleja en comentarios para poder mirar
 *       "qué pin es qué" sin cambiar de archivo. Si el overlay cambia, hay
 *       que actualizar el comentario correspondiente acá también.
 *    2) Canales ADC lógicos (macros que abstraen el índice DT del overlay).
 *    3) Prioridades de todos los hilos del sistema (una sola escala, para
 *       verlas todas juntas y no duplicar valores en cada módulo).
 *    4) Periodos, timeouts y tamaños de buffer.
 *    5) Umbrales de alarma por defecto (antes de que NVS los sobrescriba).
 *
 *  Ningún otro .c debe definir su propia prioridad de hilo, su propio
 *  período de muestreo, o su propio número de canal ADC "mágico": todos
 *  deben incluir este header y usar las macros de acá.
 *
 *  POLÍTICA DE DOCUMENTACIÓN: este código describe SOLO el estado actual del
 *  sistema. No se llevan historiales, listas de cambios ni versiones (están
 *  sujetos a modificación constante); cada comentario, README y overlay debe
 *  decir cómo es el sistema hoy y nada más.
 * ============================================================================ */

#include <zephyr/kernel.h>

/* ============================================================================
 *  ESTADO DE MÓDULOS (decisiones del equipo)
 * ============================================================================
 *  ACTIVOS:
 *   - ALMACENAMIENTO EN microSD (CONFIG_HOLTER_ENABLE_SD, por defecto y): un archivo por sesión,
 *     formato descrito en sd_format.h. CONFIG_HOLTER_ENABLE_SD=n lo desactiva: sin hilo de
 *     almacenamiento, las funciones storage_put_*() (storage_sd.h) descartan el ítem y los pines SPI quedan
 *     DESCONECTADOS. Alarmas, BLE, OLED y ECG en tiempo real no dependen de la SD.
 *   - ALIMENTACIÓN CONMUTADA (VCC): P0.13 (alto = encendido) alimenta el OLED, el DS3231, el
 *     AD8232 y la microSD (y el ADS1115). En Reposo está en bajo: ningún periférico de ese
 *     dominio responde. Solo session.c la enciende y apaga (ver vcc.h). P1.00 habilita el
 *     divisor de batería (y el VDD del ADS1115 si la placa lo conmuta) solo al medir.
 *   - Placa de interfaz (conector J3): los botones SW1 (P1.01) y SW2 (P1.02), el buzzer (P1.04) y el LED rojo
 *     (P1.06) NO SE USAN: no hay pulsaciones, alarma manual ni pitido, y sus pines quedan inactivos (ver «Pines
 *     de la interfaz» más abajo). El OLED no depende de ningún botón (OLED_ALWAYS_ON). El LED azul de la
 *     interfaz cuelga de VCC: indica «monitoreo en curso» por hardware. No hay botón de
 *     encendido. La sesión se inicia y se detiene SOLO por BLE (Session_Control).
 *     Sin pull-ups externos en I2C (los traen los módulos) ni en RESET (pull-up interno).
 *
 *  SECCIÓN DE PRESIÓN (NIBP), ACTIVA por defecto: bomba (P1.11), válvula (P0.10), sensor de
 *   presión (P0.02 DC / P0.29 AC) y todo nibp_control.c. Controlada por CONFIG_HOLTER_ENABLE_NIBP
 *   (Kconfig, por defecto y). &pwm0, &pwm2 y el nodo nibp_rail_en están en holter_common.dtsi. Con "n"
 *   (solo bring-up sin hardware de presión): no hay hilo NIBP, pines de bomba, válvula y riel
 *   DESCONECTADOS (sin salida), el SAADC muestrea solo ECG y las alarmas 0x03/0x04/0x05/0x13/
 *   0x14/0x16 y el estado NIBP_* no se generan.
 *   - RIEL DE ACTUADORES (EN en P0.09): +BATT conmutado (Q4) a la entrada del boost de 6 V de la
 *     bomba y, en paralelo, a la del buck de 3 V de la válvula; y, en la misma PCB, el sensor de presión con su amplificador
 *     AC. Lo gobierna nibp_hw.c (alias nibp_rail_en): ON desde el auto-cero de cada ciclo hasta
 *     verificar el vaciado, OFF al terminar o ante cualquier abort; nibp_hw_safe_init() lo baja al
 *     inicio de main().
 *   - IMU de 6 ejes: NO SE USA por ahora (sin hardware ni modelo definido). imu.c es un stub;
 *     imu_init()/imu_read() no se llaman. El formato de la SD reserva el tipo de trama 6 para
 *     el IMU (no se escribe nada de él hasta que exista).
 *   - ALARMA DE PAUSA / ASISTOLIA: NO existe. Si dejan de detectarse latidos, la FC se invalida
 *     (heart_rate_bpm = 0, pantalla "--") tras ECG_HR_STALE_MS, pero no se levanta ninguna alarma
 *     por ello (requeriría un código de alarma nuevo, acordado con el Nodo).
 *   - Aviso de Apagado Seguro por BLE: NO se implementa (decisión del equipo). El Apagado
 *     Seguro cierra la SD, detiene actuadores, muestra el OLED unos segundos y corta VCC; el
 *     Nodo solo se entera por la alarma de batería baja 0x11 o por pérdida de enlace.
 * ============================================================================ */

/* ============================================================================
 *  1) MAPA DE PINOUT — REFERENCIA RÁPIDA (autoritativo: holter_common.dtsi)
 * ============================================================================
 *
 *   Señal                          Pin físico   Alias / nodo DT
 *  ----------------------------------------------------------------------
 *   ADC ECG (AD8232 OUT)           P0.31 (AIN7) SAADC_AIN_ECG      (saadc_stream.c)
 *   ADC NIBP AC (post pasa-banda)  P0.29 (AIN5) SAADC_AIN_NIBP_AC  [solo durante un ciclo NIBP]
 *   ADC NIBP DC (presión)          P0.02 (AIN0) SAADC_AIN_NIBP_DC  [solo durante un ciclo NIBP]
 *     (el SAADC lo maneja saadc_stream.c por registros; &adc queda DISABLED en el overlay)
 *   I2C SDA (OLED + RTC + ADS1115) P0.06        &i2c0 (en Reposo, PM suspendido y pines desconectados)
 *   I2C SCL (OLED + RTC + ADS1115) P0.08        &i2c0
 *   Riel de actuadores, EN (6 V,    P0.09        DT_ALIAS(nibp_rail_en) [con NIBP=n queda
 *     3 V válvula y sensor de                    DESCONECTADO] (ver nibp_hw.h y holter_common.dtsi)
 *     presión; activo alto)
 *   Válvula (PWM)                  P0.10        &pwm2 canal 0 (NIBP; con NIBP=n DESCONECTADO)
 *   SW1 de la interfaz             P1.01        SIN USO: DESCONECTADO (UNUSED_PINS_LIST). El nodo user_button
 *                                               del devicetree queda solo para el banco.
 *   Habilitación de VCC (activo    P0.13        DT_ALIAS(vccen)  (EXT_VCC de la SuperMini; alimenta OLED,
 *     alto)                                                         DS3231, ADS1115 y microSD; el AD8232
 *                                                                   va siempre alimentado; ver vcc.h)
 *   SPI SCK / MOSI / MISO (SD)     P0.17/20/22  &spi1 (dominio VCC; en Reposo, PM suspendido y pines desconectados)
 *   SPI CS (microSD)               P0.24        cs-gpios de &spi1 (en Reposo DESCONECTADO: ver storage_sd.c)
 *   Divisor de batería (y VDD del  P1.00        DT_ALIAS(battmeas)  (salida; en alto SOLO al medir batería)
 *     ADS1115 si la placa lo conmuta)
 *   Buzzer PASIVO                  P1.04        SIN USO: salida fija en BAJO (INACTIVE_LOW_PINS_LIST). El nodo
 *                                               buzzer (PWM1 canal 0) del devicetree queda solo para el banco.
 *   Bomba (PWM)                    P1.11        &pwm0 canal 0 (NIBP; con NIBP=n DESCONECTADO)
 *   Lead-Off 1 (AD8232 LO+)        P1.13        DT_ALIAS(leadoff1)
 *   Lead-Off 2 (AD8232 LO-)        P1.15        DT_ALIAS(leadoff2)
 *   SW2 de la interfaz             P1.02        SIN USO: DESCONECTADO (UNUSED_PINS_LIST). El nodo patient_button
 *                                               del devicetree queda solo para el banco.
 *   LED rojo de la interfaz        P1.06        SIN USO: salida fija en BAJO (INACTIVE_LOW_PINS_LIST). El nodo
 *                                               alarm_led del devicetree queda solo para el banco.
 *   SIN USO                        P0.11, P1.01, P1.02, P1.07 y P1.10: ni entrada ni salida. unused_pins.c los
 *                                  deja DESCONECTADOS (UNUSED_PINS_LIST). P0.11 y P1.07 no llegan
 *                                  a ningún componente en la PCB v1.5.
 *   OLED SSD1306 (I2C 0x3C)        bus i2c0      DT_ALIAS(oled0)      [prioridad 1 del bus]
 *   RTC DS3231 (I2C 0x68)          bus i2c0      RTC_I2C_ADDR         [prioridad 2, período corto]
 *                                  (solo SDA/SCL: el pin INT/SQW del DS3231 NO SE USA)
 *   ADC ext. ADS1115 (I2C 0x48)    bus i2c0      BATTERY_ADC_I2C_ADDR [prioridad 3, período largo]
 *                                  (batería; el ADC externo ES el TI ADS1115, ADDR a GND; su
 *                                   VDD sale de P1.00, así que existe solo durante la medición)
 *   IMU 6 ejes                     bus i2c0      DT_ALIAS(holterimu)  [INACTIVO: no se usa por ahora]
 *   microSD (SPI, FAT16/FAT32)     bus spi1      DT_ALIAS(sddisk)     [CONFIG_HOLTER_ENABLE_SD=y, dominio VCC]
 *
 *  INT/SQW del DS3231 sin conectar (no se usa).
 *  ----------------------------------------------------------------------
 *  Para EDITAR un pin: modificar holter_common.dtsi (común a los dos boards) y actualizar este
 *  comentario. El código nunca debe usar el número de
 *  pin directamente, siempre a través de DT_ALIAS(...) o los canales
 *  ADC lógicos definidos abajo.
 */

/* ---- Pines SIN USO --------------------------------------------------------------------
 * unused_pins.c los configura como DESCONECTADOS (buffer de entrada apagado, sin pull,
 * sin salida) para que NO se lean ni manejen. Formato: X(puerto, pin). NINGÚN módulo ni
 * nodo de devicetree debe usarlos; para asignar uno, quitarlo de esta lista. P0.11, P1.07 y
 * P1.10 no llegan a ningún componente en la PCB v1.5 (el INT/SQW del DS3231 no se conecta).
 * P1.02 (SW2 de la interfaz) queda en ~1,2 V y con el buffer de entrada conectado daría lecturas al azar.
 * Excepción: el firmware de banco vuelve a configurar los pines de la interfaz (banco_io.c / banco_ui.c,
 * después de unused_pins_init()) para diagnosticarlos. */
/* Pines de la sección de presión: DESCONECTADOS (sin salida) solo con la sección desactivada
 * (CONFIG_HOLTER_ENABLE_NIBP=n, bring-up): P0.09 EN del riel, P0.10 válvula, P1.11 bomba. Con la
 * sección activa (por defecto) los maneja nibp_hw.c y no entran en la lista. */
#if defined(CONFIG_HOLTER_ENABLE_NIBP)
#define NIBP_PENDING_PINS_LIST(X)
#else
#define NIBP_PENDING_PINS_LIST(X) X(0, 9) X(0, 10) X(1, 11)
#endif
/* Pines de la microSD: DESCONECTADOS (sin salida) solo si el almacenamiento está desactivado
 * (CONFIG_HOLTER_ENABLE_SD=n): P0.17 SCK, P0.20 MOSI, P0.22 MISO, P0.24 CS. Con la SD activa los
 * maneja storage_sd.c (ver más arriba). */
#if defined(CONFIG_HOLTER_ENABLE_SD)
#define SD_PENDING_PINS_LIST(X)
#else
#define SD_PENDING_PINS_LIST(X) X(0, 17) X(0, 20) X(0, 22) X(0, 24)
#endif
/* ---- Pines de la interfaz (botones, buzzer y LED rojo): INACTIVOS en el firmware de monitoreo ----
 * Los botones (SW1 P1.01, SW2 P1.02), el buzzer (P1.04) y el LED rojo de la alarma manual (P1.06) ya no tienen
 * ninguna lógica: no hay pulsación larga, ni doble pulsación, ni alarma manual, ni pitido.
 *   - SW1 y SW2: DESCONECTADOS como cualquier pin sin uso (no se leen: su ruido no puede generar interrupciones).
 *   - Buzzer y LED rojo: salida fija en BAJO (INACTIVE_LOW_PINS_LIST). Un pin flotante en la base del transistor
 *     del buzzer podría hacerlo conducir o zumbar; en bajo queda cortado. El periférico PWM1 del buzzer sigue
 *     declarado en el devicetree (lo usa el firmware de banco) pero nadie lo arranca.
 * El firmware de BANCO (CONFIG_HOLTER_BANCO) sí usa estos pines: ahí las dos listas quedan vacías. */
#if defined(CONFIG_HOLTER_BANCO)
#define IFACE_UNUSED_PINS_LIST(X)
#define INACTIVE_LOW_PINS_LIST(X)
#else
#define IFACE_UNUSED_PINS_LIST(X) X(1, 1)
#define INACTIVE_LOW_PINS_LIST(X) X(1, 4) X(1, 6)
#endif
#define UNUSED_PINS_LIST(X) \
	X(0, 11) X(1, 2) X(1, 7) X(1, 10) IFACE_UNUSED_PINS_LIST(X) NIBP_PENDING_PINS_LIST(X) SD_PENDING_PINS_LIST(X)

/* ---- Riel de actuadores: EN en P0.09 --------------------------------------------------------
 * Alimenta el boost de 6 V de la bomba (módulo externo en J19) y el buck de 3 V de la válvula (módulo
 * externo en J21; los dos toman +BATT conmutado por Q4, en paralelo) y el sensor de presión con su
 * amplificador AC. El nodo de devicetree (alias nibp_rail_en, activo en alto)
 * vive en holter_common.dtsi. Con CONFIG_HOLTER_ENABLE_NIBP=n P0.09 queda DESCONECTADO
 * (unused_pins.c). Con NIBP activo lo maneja SOLO nibp_hw.c: BAJO en el arranque (nibp_hw_safe_init),
 * ON al empezar el auto-cero de cada ciclo (nibp_hw_rail_on) y OFF después de verificar el vaciado o
 * ante cualquier abort (nibp_hw_rail_off). Con el riel apagado la válvula se abre sola; con el riel
 * encendido y duty 0 también está abierta. */
#define NIBP_RAIL_SETTLE_MS   50   /* espera tras encender el riel, arranque del boost y del buck (TODO-CONFIRM: medir) */

/* Pines de bomba (PWM0) y válvula (PWM2), declarados en holter_common.dtsi. Solo los usa
 * nibp_hw_safe_init() para dejarlos en BAJO por registro al arrancar. Deben coincidir con
 * pwm0_default y pwm2_default de holter_common.dtsi (no se agrega ningún pin). */
#define NIBP_PUMP_PIN_PORT    1    /* P1.11, PWM0 canal 0 */
#define NIBP_PUMP_PIN_NUM     11
#define NIBP_VALVE_PIN_PORT   0    /* P0.10, PWM2 canal 0 */
#define NIBP_VALVE_PIN_NUM    10

/* ---- SAADC por PPI + EasyDMA (saadc_stream.c) -------------------------------
 * El firmware NO usa el subsistema ADC de Zephyr ni nrfx_saadc: saadc_stream.c
 * es el único dueño de SAADC, TIMER3 y de 2 canales PPI (&adc = disabled).
 *
 *   TIMER3 (COMPARE0, ECG_SAMPLE_RATE_HZ) --PPI--> SAADC.TASKS_SAMPLE
 *   SAADC.EVENTS_END --PPI--> SAADC.TASKS_START        (siguiente buffer)
 *   SAADC --EasyDMA--> anillo de SAADC_NBUF buffers en RAM
 *
 * Entradas analógicas (AINx del SAADC, NO el número de pin):                  */
#define SAADC_AIN_ECG              7   /* P0.31 / AIN7, AD8232 OUT              */
#define SAADC_AIN_NIBP_DC          0   /* P0.02 / AIN0, presión DC (manga)      */
#define SAADC_AIN_NIBP_AC          5   /* P0.29 / AIN5, presión AC (pasa-banda) */

/* Conversión: ganancia 1/6 y referencia interna 0.6 V -> fondo de escala 3.6 V.
 * Single-ended: código 0..(2^bits - 1); ruido/offset cerca de 0 V puede dar
 * códigos levemente negativos (int16). */
#define ADC_RESOLUTION_BITS        14  /* 8, 10, 12 o 14. 14 es el MÁXIMO del SAADC del nRF52840 y es
                                        * el que se usa. El código ECG llega a 16383: el dashboard
                                        * del Nodo debe escalar en el rango 0-16383. */
#define ADC_MAX_CODE               ((1 << ADC_RESOLUTION_BITS) - 1)
/* Factor para llevar a "cuentas de 14 bits" los umbrales que se calibraron pensando en 12 bits
 * (ruido, derivada del detector R, amplitud mínima de latido): 14 bits -> x4. */
#define ADC_SCALE_VS_12BIT         ((float)(ADC_MAX_CODE + 1) / 4096.0f)
/* Ningún pin puede superar VDD, así que el código máximo ALCANZABLE es menor que ADC_MAX_CODE
 * (que corresponde al fondo de escala de 3.6 V). Con VDD = 3.3 V: 15018; con 3.0 V: 13653.
 * ecg_analysis.c calcula el umbral de saturación superior sobre este código. TODO-CONFIRM: poner
 * la tensión REAL de VDD de la placa (la salida del AD8232 puede saturar antes, ver ecg_analysis.c). */
#define ADC_VDD_MV                 3300
#define ADC_FULL_SCALE_MV          3600   /* 0.6 V / (1/6) */
BUILD_ASSERT(ADC_VDD_MV > 0 && ADC_VDD_MV <= ADC_FULL_SCALE_MV, "ADC_VDD_MV fuera de rango");
#define ADC_REACHABLE_MAX_CODE     ((ADC_VDD_MV * (ADC_MAX_CODE + 1)) / ADC_FULL_SCALE_MV)
#define SAADC_ACQ_TIME_US          40  /* 3, 5, 10, 15, 20 o 40 us (fuente de alta Z) */
#define SAADC_OVERSAMPLE_LOG2      4   /* 2^4 = 16 conversiones por canal y por disparo
                                        * (modo Burst, promedio en hardware). 16x es el MÁXIMO que cabe
                                        * con los 3 canales (ECG+DC+AC) a 250 Hz y 40 us de adquisición:
                                        * 3 x 16 x 42 us = 2.0 ms <= 3 ms (75 % del período de 4 ms,
                                        * BUILD_ASSERT en saadc_stream.c). 32x daría 4.0 ms: no cabe. */

/* Geometría de los buffers EasyDMA (ver saadc_stream.h):
 *   solo ECG  : 50 tramas x 1 canal  = 200 ms  -> ISR a 5 Hz (= Fast_Telemetry)
 *   ECG + NIBP: 5  tramas x 3 canales = 20 ms  -> 1 muestra de presión a 50 Hz   */
#define SAADC_ECG_FRAMES_PER_BUF   ECG_SAMPLES_PER_PACKET
#define SAADC_NIBP_DECIMATION      (ECG_SAMPLE_RATE_HZ / NIBP_SAMPLE_RATE_HZ)
#define SAADC_NBUF                 8   /* anillo: 8 x 200 ms = 1.6 s de holgura ante un
                                        * hilo consumidor retrasado (en NIBP: 160 ms) */
#define SAADC_NIBP_QUEUE_LEN       64  /* muestras de 50 Hz en cola hacia el hilo NIBP */
#define SAADC_IRQ_PRIO             3   /* nivel NVIC 3 */

/* ---- Bus I2C compartido (i2c0: P0.06 SDA / P0.08 SCL, 400 kHz) --------------
 * El OLED se accede vía driver Zephyr (nodo DT ssd1306@3c). El RTC y el ADC
 * externo se acceden por I2C directo a través de i2c_bus.c, que arbitra el
 * bus: OLED > RTC > ADC. Ningún otro módulo debe llamar a i2c_write/read. */
#define RTC_I2C_ADDR               0x68   /* DS3231 */
#define BATTERY_ADC_I2C_ADDR       0x48   /* TI ADS1115 (16 bit, I2C), pin ADDR a GND */
#define BATTERY_ADC_MODEL          "ADS1x15"   /* ADC EXTERNO de la batería. La PCB v2 monta un ADS1015 (12 bit):
                                                 * entrega el dato alineado a la izquierda en los mismos 16 bit, así
                                                 * que la escala (0,125 mV por cuenta de 16 bit) y la configuración
                                                 * 0xC383 sirven igual (en el ADS1015 DR=100 son 1600 SPS). */

/* ============================================================================
 *  2) FRECUENCIAS DE MUESTREO Y PROTOCOLO BLE (MON-1, ECG-3).
 *     ECG_SAMPLES_PER_PACKET y el formato de Fast_Telemetry DEBEN coincidir
 *     con Nodo/src/holter_protocol.h.
 * ============================================================================ */
#define ECG_SAMPLE_RATE_HZ        250
#define NIBP_SAMPLE_RATE_HZ       50
#define ECG_SAMPLES_PER_PACKET    50   /* 250 Hz / 50 = notify Fast_Telemetry a 5 Hz */
#define IMU_AXES                  6    /* 3 acel + 3 giro: 6 canales */
#define MAX_ACTIVE_ALARMS         16

/* Parámetros de conexión BLE (coexistencia WiFi/BLE en el Nodo, que es un ESP32 con UN solo
 * radio compartido entre su AP WiFi y BLE). Un intervalo algo más largo y un supervision
 * timeout generoso dan margen cuando el WiFi del Nodo ocupa el radio varios intervalos
 * seguidos: así la pérdida de unos eventos de conexión es tolerable en vez de terminar en
 * "connection timeout". DEBEN coincidir con BLE_CONN_* de Nodo/src/ble_client.cpp y con
 * CONFIG_BT_PERIPHERAL_PREF_* de prj.conf.
 * Unidades BLE: intervalo en pasos de 1.25 ms, timeout en pasos de 10 ms.
 * Regla de validez: timeout > (1 + latencia) * intervalo_max * 2. */
#define BLE_CONN_INTERVAL_MIN_UNITS   24    /* 30 ms */
#define BLE_CONN_INTERVAL_MAX_UNITS   40    /* 50 ms */
#define BLE_CONN_LATENCY              0
#define BLE_CONN_TIMEOUT_UNITS        400   /* 4 s */

/* Advertising en dos etapas (consumo en Reposo o sin el Nodo cerca). Nunca se detiene: sin advertising no
 * hay reconexión posible.
 *   - RÁPIDO (30-60 ms, BT_LE_ADV_CONN_FAST_1) durante BLE_ADV_FAST_WINDOW_S tras encender y tras cada
 *     desconexión: un corte breve se recupera en una fracción de segundo.
 *   - LENTO (500-700 ms) después: ~90 % menos corriente de advertising. El Nodo lo sigue encontrando: su
 *     escaneo de 5 s (30 ms cada 100 ms) ve ~8 anuncios, y su conexión directa por MAC escanea al 100 %.
 * Unidades: 0.625 ms. */
#define BLE_ADV_FAST_WINDOW_S         45
#define BLE_ADV_SLOW_INT_MIN_UNITS    800   /* 500 ms */
#define BLE_ADV_SLOW_INT_MAX_UNITS    1120  /* 700 ms */

/* ATT_MTU mínimo para notificar Fast_Telemetry completa: payload + 3 B de cabecera ATT.
 * Con el MTU por defecto (23 B) el payload máximo es 20 B y el paquete de 102 B (100 B de ECG + 2 B de
 * contador) no cabe (Zephyr lo truncaría), por eso no se notifica hasta tener el MTU negociado. */
#define BLE_FAST_TEL_SAMPLE_BYTES     (ECG_SAMPLES_PER_PACKET * 2)   /* 50 muestras u16 LE */
#define BLE_FAST_TEL_SEQ_BYTES        2                              /* contador de paquete u16 LE, al FINAL */
#define BLE_FAST_TEL_PAYLOAD_BYTES    (BLE_FAST_TEL_SAMPLE_BYTES + BLE_FAST_TEL_SEQ_BYTES)   /* 102 B */
#define BLE_FAST_TEL_MIN_ATT_MTU      (BLE_FAST_TEL_PAYLOAD_BYTES + 3)

/* ============================================================================
 *  3) PRIORIDADES DE HILOS.
 *     Escala de Zephyr: 0 = más alta (cooperativo cuando <0; acá se usan
 *     todas preemptivas, valores positivos, en línea con las prioridades
 *     de interrupción NVIC de nivel 2/3/5 del hardware).
 *     Números MÁS BAJOS = MÁS PRIORIDAD.
 * ============================================================================ */
/* Sin workqueue de emergencia para la presión: el corte de sobrepresión real lo hace el hardware
 * (COMP -> PPI -> GPIOTE sobre P0.09, sin CPU, ver nibp_hw.c); la ISR del COMP (y el callback del
 * k_timer de 180 s) solo levantan un flag atómico, y el hilo NIBP (prio 4, abajo) lo completa
 * (alarma + registro) en su propio lazo. */
#define PRIO_ANALYSIS_THREAD           2  /* ECG: muestreo/filtro/detección R, tiempo real */
#define PRIO_NIBP_CONTROL_THREAD       4  /* Hilo de Control NIBP */
#define PRIO_LEAD_OFF_WORK             6  /* Debounce lead-off (workqueue propia) */
#define PRIO_SESSION_THREAD            7  /* Secuencia de inicio/parada del monitoreo (session.c) */
#define PRIO_STORAGE_THREAD            8  /* Almacenamiento SD (incluye flash_write) */
#define PRIO_UI_THREAD                 9  /* OLED / buzzer */
#define PRIO_BLE_NOTIFY_THREAD         9  /* Fast_Telemetry (ECG en vivo): telemetría = prioridad BAJA. Bajo la
                                            * adquisición, la NIBP, la sesión y la SD; nunca espera buffers
                                            * BLE (descarta si el enlace está saturado, ver ble_gatt.c), así
                                            * que no retiene nada. Slow_Telemetry y Alarms salen de la
                                            * workqueue del sistema, donde Zephyr tampoco espera buffers. */
#define PRIO_I2C_SERVICE_THREAD        10 /* Hilo de servicio I2C (RTC + ADC batería): por debajo de
                                            * la UI (9) para que el OLED gane el bus */
#define PRIO_WATCHDOG_THREAD           10 /* Supervisión: baja prioridad a propósito,
                                            * para que si el sistema está tan cargado
                                            * que ni siquiera este hilo corre, el WDT
                                            * de hardware expire y resetee. */

#define PRIO_SD_SYNC_THREAD            11 /* Envío del histórico de la SD al Nodo: bajo el supervisor (si este
                                            * envío ocupara la CPU, el supervisor igual corre) */

/* Hilos de diagnóstico (diag.c, solo con CONFIG_HOLTER_DIAG=y): por debajo de todo lo demás. */
#define PRIO_DIAG_SAMPLER_THREAD       12 /* muestrea K/M/C/L/X/G/Q (10 Hz) */
#define PRIO_DIAG_PRINT_THREAD         13 /* único que llama a printk */

/* ISR del comparador COMP (corte por hardware de la presión, paso 5; nibp_hw.c). Nivel NVIC, no
 * la escala de hilos de arriba: NVIC 2, igual que el detalle de hilos/ISR de §4.11 del plan
 * (por debajo de SAADC en NVIC 3, por encima de todo lo demás salvo el propio hardware). */
#define NIBP_COMP_IRQ_PRIO             2

/* ============================================================================
 *  4) PERIODOS Y TIMEOUTS
 * ============================================================================ */
#define LEAD_OFF_DEBOUNCE_MS       50
/* OLED sin botón: la interfaz ya no tiene pulsadores ni buzzer (ver «Pines de la interfaz» más arriba), así que
 * la pantalla no puede depender de una pulsación.
 *   OLED_ALWAYS_ON = 1: con el monitoreo iniciado la pantalla queda ENCENDIDA todo el tiempo (texto de inicio
 *                       START_SPLASH_MS y después la pantalla normal, refrescada a 1 Hz) hasta detener.
 *   OLED_ALWAYS_ON = 0: ahorro de energía. Se enciende sola al iniciar (texto + START_NORMAL_MS de pantalla
 *                       normal) y cada vez que se levanta una alarma (OLED_DISPLAY_TIMEOUT_MS), y se apaga. */
#define OLED_ALWAYS_ON             1
#define OLED_DISPLAY_TIMEOUT_MS    10000  /* con OLED_ALWAYS_ON = 0: apaga el OLED 10 s después de una alarma */
#define OLED_REFRESH_PERIOD_MS     1000   /* refresco a 1 Hz (MON-1) */

/* ---- Inicio y parada del monitoreo (session.c) -----------------------------------
 * Línea de tiempo del inicio (t = 0 cuando llega Session_Control start):
 *   +VCC_ON_DELAY_MS            VCC ON
 *   +VCC_SETTLE_MS              fin de la espera (DS3231, SSD1306, ADS1115, microSD): se reanuda el bus I2C, se
 *                               vacían las alarmas y se abre la estabilización
 *   + <= START_BATT_REQUEST_TIMEOUT_MS  batería medida (solo informativa: NADA cancela el inicio; sin lectura, o
 *                               con la batería baja, se inicia igual y battery_monitor.c sigue reintentando)
 *   enseguida                   lead-off habilitado, arranca la adquisición ECG y empieza ECG_SETTLE_MS;
 *                               hora escrita y verificada en el DS3231 (si falla se inicia igual: las tramas
 *                               llevan «hora inválida» y rtc_time.c reintenta cada RTC_RESYNC_PERIOD_MS)
 *   después                     OLED encendido con el texto de inicio (START_SPLASH_MS); la SD abre su archivo
 *   +ECG_SETTLE_MS              (desde la adquisición) fin de la estabilización: se habilitan 0x10 y 0x12
 *   +START_SPLASH_MS            el OLED pasa a la pantalla normal (y queda encendida, ver OLED_ALWAYS_ON)
 * La SD se inicializa en su propio hilo; los bloques de ECG esperan en la cola. */
#define VCC_ON_DELAY_MS            5
#define VCC_SETTLE_MS              300    /* TODO-CONFIRM con VT: recuperación del DS3231 (~250 ms), SSD1306 y microSD */
#define ECG_SETTLE_MS              2000   /* estabilización del AD8232: 0x10 y 0x12 suprimidas; TODO-CONFIRM */
#define START_SPLASH_MS            8000   /* OLED: texto "Monitoreo iniciado" + hora */
#define START_NORMAL_MS            5000   /* OLED: pantalla normal tras el texto (solo con OLED_ALWAYS_ON = 0: luego se apaga) */
#define SHUTDOWN_SCREEN_MS         3000   /* Apagado Seguro: tiempo que se deja ver la pantalla antes de cortar VCC */
#define SESSION_STOP_SD_TIMEOUT_MS 3000   /* espera máxima al cierre ordenado de la SD en la parada */
#define SESSION_DRAIN_MS           60     /* margen entre detener el ECG y cerrar el archivo (batch en vuelo) */
#define START_BATT_REQUEST_TIMEOUT_MS 2500 /* lectura de batería al iniciar (session.c): si no llega, se inicia igual.
                                            * Cubre el asentamiento de 1 s del divisor (BATTERY_SETTLE_MS) */
/* battery_monitor.c comprueba al compilar que la lectura (asentamiento del divisor + conversión + sondeo del
 * ADS) quepa en la mitad de este plazo. */

#define NIBP_DAY_START_HOUR        7
#define NIBP_DAY_END_HOUR          23
#define NIBP_PERIOD_DAY_MIN        15     /* POR DEFECTO; se cambia desde el Modo Técnico (TECH_NIBP_PERIOD_MIN) */
#define NIBP_PERIOD_NIGHT_MIN      60

/* ---- Planificador por slots absolutos del RTC (plan §4.2, paso 10; lógica pura en nibp_sched.c) ----
 * Día [NIBP_DAY_START_HOUR, NIBP_DAY_END_HOUR) cada «intervalo de día» (15 min por defecto: 64 slots) y noche
 * cada NIBP_PERIOD_NIGHT_MIN (8 slots). Cada periodo debe dividir a una hora. Sin hora en el RTC (no se pudo
 * programar) el planificador usa el mismo intervalo de día como periodo fijo contado desde el inicio. */
#define NIBP_START_DELAY_S            60      /* medición de arranque (prueba funcional) y guarda "no antes de 60 s
                                               * desde el inicio" (> ECG_SETTLE_MS). No ocupa un slot. */
#define NIBP_RETRY_DELAY_S            120     /* S4: una medición INVÁLIDA se reintenta una vez, solo de día */
#define NIBP_SLOT_LATE_MAX_S          120     /* un slot detectado con más atraso que esto se omite (no se acumula) */
#define NIBP_PERIOD_MIN_ALLOWED       5       /* intervalo de día más corto que acepta el Modo Técnico: tiene que
                                               * ser mayor que el reintento y que el atraso tolerado (120 s) */
#define NIBP_SCHED_POLL_MS            1000    /* el hilo se despierta como máximo cada esto (o por el semáforo de abort/stop) */
#define NIBP_SCHED_POLL_MS            1000    /* el hilo se despierta como máximo cada esto (o por el semáforo de abort/stop) */
/* BUILD DE PRUEBA (CONFIG_HOLTER_TEST, holter_test.conf; PROTOCOLO_VALIDACION.md §6): el planificador usa SIEMPRE el
 * periodo fijo desde el inicio de la sesión (aunque la hora esté programada), con este periodo y SIN reintentos.
 * Con 330 s (sesión de 15 min = 5 reposo + 5 ejercicio + 5 golpes): medición de arranque a los 60 s (reposo), slots
 * a los 5:30 (ejercicio) y 11:00 (golpes); el siguiente caería a los 16:30, fuera de la sesión. Aun con el peor
 * ciclo (~150 s: inflado 20 s + tope de desinflado 120 s) P3 termina a los ~13:30, antes del minuto 15. En este modo el periodo no necesita dividir a una
 * hora. Sin efecto en producción. */
#define HOLTER_TEST_NIBP_PERIOD_S     330
/* Build de prueba: un ciclo OMITIDO por algo pasajero (lectura de batería fallida o vieja, SAADC, cambio de estado)
 * se reintenta UNA vez a los 30 s, para no perder la medición de esa fase (sin reintento, una falla de I2C de
 * 300 ms dejaría la fase sin presión). Con 30 s la medición sigue dentro de su fase aun con el peor ciclo (~150 s):
 * 1:30, 6:00 y 11:30 terminan antes de 5:00, 10:00 y 15:00. Las lecturas INVÁLIDAS y los abortos NO se reintentan
 * (el resultado de esa fase es el que salió). Con el pack bajo tampoco. */
#define HOLTER_TEST_NIBP_RETRY_DELAY_S 30
/* Batería y ciclo de presión: NINGUNA lectura de batería impide medir. Antes de cada ciclo se pide una lectura
 * (queda como métrica del ciclo y es la que evalúa la alarma 0x11 y el Apagado Seguro, que no cambian); si no
 * llega, es vieja o el pack está bajo, el ciclo se hace igual. Lo único que apaga el equipo por batería es el
 * Apagado Seguro de battery_monitor.c (BATTERY_SHUTDOWN_PACK_V confirmado BATTERY_SHUTDOWN_CONFIRM_N veces). */
#define NIBP_BATT_MAX_AGE_MS          60000   /* una lectura más vieja que esto no se anota como la del ciclo */
#define NIBP_BATT_REQUEST_TIMEOUT_MS  2500    /* espera máx. de battery_monitor_request_now(): cubre el asentamiento
                                               * de 1 s del divisor (BATTERY_SETTLE_MS); el hilo NIBP pide un plazo
                                               * al supervisor mientras espera */
/* Portadoras PWM, una por actuador (periféricos PWM distintos: PWM0 bomba, PWM2 válvula, ver
 * holter_common.dtsi).
 *  - Válvula a 10 Hz, como el banco de pruebas que funcionó (presion.cpp, VALVE_HZ_DEFAULT): con 100 ms de
 *    periodo el solenoide alcanza a abrir y cerrar del todo en cada pulso y el caudal queda proporcional al
 *    duty; el volumen de la manga hace de filtro. A 100 Hz (10 ms) un solenoide pequeño no alcanza a
 *    moverse con duties altos: queda casi siempre sellado y el lazo de desinflado no tiene actuador lineal.
 *    El rizado de 10 Hz que deja en la presión queda bajo el ruido tras el pasa-banda AC (0,5-5 Hz) y la
 *    separación mínima entre picos (0,2 s) del algoritmo oscilométrico, que no cambia.
 *  - Bomba: 100 Hz. El banco usa 20 kHz, pero con su etapa de compuerta propia ("activo en
 *    bajo"): a 20 kHz una compuerta manejada directo por un GPIO del nRF52840 conmuta lento y calienta el
 *    MOSFET. Casi todo el inflado va a 100 % (continua, sin conmutar), así que la portadora solo pesa en la
 *    rampa de arranque y en la aproximación. Subirla a 20000 SOLO si la placa tiene un driver de compuerta
 *    como el del banco. */
#define NIBP_PUMP_PWM_HZ              100
#define NIBP_VALVE_PWM_HZ             10

/* ---- Calibración de la ruta DC (sensor de la PCB v2) -----------------------------------------------------
 * Recta del sensor, valores POR DEFECTO (medidos en la placa, 10 dic 2026):
 *     manga a la atmósfera (0 mmHg)  ->  NIBP_CAL_ZERO_MV  =  80 mV
 *     NIBP_CAL_SPAN_MMHG = 190 mmHg  ->  NIBP_CAL_SPAN_MV  = 350 mV
 * o sea (350 - 80) / 190 = 1,4211 mV/mmHg. La conversión del firmware es
 *     mmHg = (código - zero_code) x (mV por código) / (mV por mmHg)
 * con zero_code medido en CADA ciclo (auto-cero): de la recta solo se usa la PENDIENTE; el cero de arriba es
 * nada más que el extremo bajo con el que se calcula, y el valor inicial antes del primer ciclo.
 * Los tres números se cambian SIN recompilar desde el Modo Técnico del Nodo (TECH_CAL_*, más abajo); estos son
 * los que valen mientras no se haya guardado otra cosa en flash. */
#define NIBP_CAL_ZERO_MV              80
#define NIBP_CAL_SPAN_MV              350
#define NIBP_CAL_SPAN_MMHG            190
#define NIBP_DC_ZERO_MV               ((float)NIBP_CAL_ZERO_MV)
#define NIBP_DC_MV_PER_MMHG           ((float)(NIBP_CAL_SPAN_MV - NIBP_CAL_ZERO_MV) / (float)NIBP_CAL_SPAN_MMHG)   /* 1,4211 */
#define ADC_MV_PER_CODE               ((float)ADC_FULL_SCALE_MV / (float)(ADC_MAX_CODE + 1))   /* 0,2197 mV */
#define NIBP_DC_OFFSET_CODE           (NIBP_DC_ZERO_MV / ADC_MV_PER_CODE)                     /* 364,1 */
#define NIBP_DC_MMHG_PER_CODE         (ADC_MV_PER_CODE / NIBP_DC_MV_PER_MMHG)                 /* 0,1546 */
BUILD_ASSERT(NIBP_CAL_SPAN_MV > NIBP_CAL_ZERO_MV && NIBP_CAL_SPAN_MMHG > 0, "recta de calibración de presión inválida");
/* Ruta AC: ganancia NOMINAL de la etapa pasa-banda (simulación del informe, 34,7 dB). Solo sirve para
 * expresar la amplitud de las oscilaciones en mmHg en el análisis local del Nodo (se graba en el
 * encabezado de la SD); el algoritmo usa razones de amplitud y no depende de ella. */
#define NIBP_AC_GAIN_NOMINAL          54.3f

/* ---- Presión máxima: la ÚNICA condición que detiene una medición ---------------------------------------
 * NIBP_MAX_PRESSURE_MMHG, medida respecto del cero del ciclo (auto-cero), con dos cortes independientes:
 *   - Software (nibp_control.c): NIBP_SW_CUT_CONSECUTIVE muestras de 20 ms SEGUIDAS en o sobre el máximo (no una
 *     sola, para no cortar por un pico de ruido). Corte inmediato del riel (nibp_hw_cut()) y alarma 0x13.
 *   - Hardware (nibp_hw.c, COMP + PPI + GPIOTE, sin CPU): el comparador analógico del nRF52840 mira P0.02/AIN0 (el
 *     mismo pin de la ruta DC del SAADC) y su EVENTS_UP baja el riel P0.09 por PPI. Su umbral es una TENSIÓN, así
 *     que se calcula en CADA ciclo con el cero recién medido y la calibración vigente:
 *         V_disparo = V_cero + NIBP_MAX_PRESSURE_MMHG x (mV por mmHg)
 *     nibp_hw_overpressure_arm() elige la referencia interna más baja que lo alcanza (1,2 / 1,8 / 2,4 V) y el
 *     primer escalón del comparador EN o SOBRE esa tensión: V_up = (THUP + 1) / 64 x V_ref. Con 1,2 V el escalón
 *     es de 18,75 mV (13 mmHg con la recta por defecto): el corte por hardware cae entre el máximo y ~13 mmHg más
 *     (más el +-3 % del bandgap), o sea DESPUÉS del corte por software, del que es respaldo si el hilo se cuelga.
 * La ISR del COMP solo levanta un flag atómico; el hilo NIBP completa la notificación (alarma 0x13 + registro). */
#define NIBP_MAX_PRESSURE_MMHG        280.0f
#define NIBP_SW_CUT_MMHG              NIBP_MAX_PRESSURE_MMHG
#define NIBP_SW_CUT_CONSECUTIVE       2       /* 2 muestras de 20 ms seguidas, no una sola (§4.9) */
#define NIBP_HW_CUT_MMHG              NIBP_MAX_PRESSURE_MMHG   /* nominal: el real es el escalón siguiente del COMP */
#define NIBP_COMP_HYST_STEPS          3       /* THDOWN = THUP - 3 escalones (histéresis para rearmar) */
#define NIBP_COMP_GPIOTE_CH           7       /* canal GPIOTE reservado para el corte HW sin CPU (el
                                               * nRF52840 tiene 8: 0-7). El canal es fijo y no se reserva
                                               * con nrfx: nibp_hw_overpressure_arm() comprueba en ejecución
                                               * que esté libre (MODE = Disabled) y, si no, devuelve -EBUSY y
                                               * el ciclo sigue solo con el corte por software. */

/* ---- PWM de bomba (PWM0) y válvula (PWM2) (plan, paso 4; lo gobierna nibp_hw.c) --------
 * Válvula NA (normalmente ABIERTA: sin energía deja salir el aire): ENERGIZADA = SELLADA (sin energía se abre sola = fail-safe, y el riel P0.09 OFF
 * la deja sin energía). Por eso el duty de la válvula es la fracción del tiempo SELLADA: más
 * duty = desinflado más lento. nibp_hw.c tiene un BUILD_ASSERT: con 0 (válvula que se abre al
 * energizarse) quedaría SELLADA ante cualquier pérdida del riel, y eso no se admite. */
#define NIBP_VALVE_ENERGIZED_SEALS    1
/* Nivel del pin P0.10 (S~ de la placa de la válvula), valor POR DEFECTO: la placa INVIERTE. S~ en BAJO = válvula
 * energizada = SELLADA; S~ en ALTO = sin energía = ABIERTA (verificado en el banco, 8-9 dic 2026). Con 1 el PWM de
 * la válvula va con PWM_POLARITY_INVERTED (el duty sigue siendo la fracción SELLADA) y en reposo, en el arranque y
 * en los cortes el pin se deja en ALTO; con 0, al revés. Se cambia SIN recompilar desde el Modo Técnico del Nodo
 * (TECH_VALVE_INVERTED): nibp_hw.c aplica la polaridad vigente al empezar cada ciclo, con el riel apagado. La
 * seguridad ante la pérdida de energía no depende de esto: el riel P0.09 OFF le quita la alimentación a la válvula
 * y la válvula NA se abre sola, sea cual sea el nivel de S~. */
#define NIBP_VALVE_PWM_INVERTED       1

/* Perfil de la bomba durante el inflado (tres tramos):
 *   1) Arranque suave: de START a RUN en NIBP_PUMP_RAMP_STEPS escalones de NIBP_PUMP_RAMP_STEP_MS
 *      (30 -> 100 % en 16 escalones, 1,5 s, como el banco): evita el pico de corriente del motor
 *      (VT-20 midió 1,93 A en vacío con arranque directo).
 *   2) Régimen a NIBP_PUMP_RUN_DUTY_PCT (100 %): inflado lo más rápido posible.
 *   3) Aproximación: en los últimos NIBP_INFLATE_APPROACH_MMHG antes del corte el duty baja linealmente
 *      hasta NIBP_PUMP_APPROACH_DUTY_PCT. Al cortar con poco caudal la presión casi no sigue subiendo
 *      (sin sobrepaso) y la retención y el desinflado parten de un punto conocido. Si la presión se
 *      estanca en la aproximación, la bomba vuelve a régimen (NIBP_APPROACH_STALL_*). */
#define NIBP_PUMP_START_DUTY_PCT      30      /* TODO-CONFIRM con VT-20: bajar si el pico > 1,5 A */
#define NIBP_PUMP_RUN_DUTY_PCT        100     /* duty de régimen del inflado: rápido */
#define NIBP_INFLATE_APPROACH_MMHG    15.0f   /* zona de aproximación antes del corte */
/* Duty al llegar al corte. Con menos (p. ej. 45 %), justo en el tramo de MÁS contrapresión (≈ 165-178 mmHg) la
 * bomba queda con menos de la mitad de su par y puede detenerse sin llegar al objetivo (el banco nunca baja de
 * 80 %). 65 % conserva una aproximación suave, y si igual se estanca (NIBP_APPROACH_STALL_MS sin subir) se vuelve a
 * NIBP_PUMP_RUN_DUTY_PCT hasta el corte. */
#define NIBP_PUMP_APPROACH_DUTY_PCT   65
#define NIBP_APPROACH_STALL_MS        1000    /* en la aproximación, sin subir NIBP_APPROACH_STALL_MMHG en este tiempo */
#define NIBP_APPROACH_STALL_MMHG      1.0f    /* -> bomba de vuelta a régimen hasta el corte */
/* Arranque suave como el banco (30 % -> régimen en 1,5 s): el pico de arranque del motor
 * (VT-20: 1,93 A directo) se reparte y el boost de 6 V no entra en límite de corriente, que es lo que en la
 * práctica deja a la bomba "sin arranque". 1,5 s más lento al empezar, nada en el total del inflado. */
#define NIBP_PUMP_RAMP_STEPS          16
#define NIBP_PUMP_RAMP_STEP_MS        100
/* ---- Inflado adaptativo (PRS-1, plan §4.3, paso 9) ---------------------------------------------
 * Objetivo = clamp(última PAS válida + NIBP_INFLATE_PAS_MARGIN_MMHG, MIN, MAX); sin lectura previa, el
 * primero es NIBP_INFLATE_FIRST_TARGET_MMHG (180 mmHg: cubre una PAS de hasta ~170 sin depender de una
 * lectura previa; con una PAS mayor la primera lectura sale inválida por "primer latido alto" y el ciclo
 * siguiente, reintento incluido, sube NIBP_INFLATE_RAISE_MMHG). Si en el ciclo anterior el primer latido ya superaba el 70 %
 * de la amplitud máxima (el inflado quedó bajo y la lectura fue inválida) el siguiente sube
 * NIBP_INFLATE_RAISE_MMHG. La bomba se corta NIBP_INFLATE_LEAD_MMHG antes del objetivo (inercia).
 * El tope MAX debe dejar >= 35 mmHg bajo el corte por hardware (NIBP_HW_CUT_MMHG, ~265):
 * BUILD_ASSERT más abajo. */
#define NIBP_INFLATE_FIRST_TARGET_MMHG 180.0f  /* objetivo por defecto (primer ciclo de la sesión) */
#define NIBP_INFLATE_PAS_MARGIN_MMHG   30.0f
#define NIBP_INFLATE_MIN_MMHG          120.0f
#define NIBP_INFLATE_MAX_MMHG          220.0f  /* <= corte HW (265) - 35 */
#define NIBP_INFLATE_RAISE_MMHG        40.0f
#define NIBP_INFLATE_LEAD_MMHG         2.0f    /* con la aproximación lenta la inercia es de 1-2 mmHg */
#define NIBP_CUFF_MAX_PRESSURIZED_MS  180000  /* PRS-4 / alarma 0x16: manga presurizada más de 180 s */
#define NIBP_SAMPLE_WAIT_MS           100     /* espera máx. de UNA muestra de presión (50 Hz = 20 ms) */
#define NIBP_SAMPLE_MISS_MAX          5       /* muestras seguidas sin llegar -> falla del sensado:
                                                * se corta la bomba y se abre la válvula */
#define NIBP_MODE_SWITCH_WAIT_MS      1000    /* espera máx. a que el SAADC pase a ECG+NIBP: el cambio
                                                * se aplica al inicio del siguiente buffer (<= 200 ms) */
#define NIBP_INFLATE_TIMEOUT_MS       20000   /* inflado: máximo 20 s (Tabla XXXIII pide <= 15 s típico) */
#define NIBP_DEFLATE_TIMEOUT_MS       120000  /* tope de la fase de desinflado controlado (plan §4.4). Con
                                                * NIBP_CUFF_MAX_PRESSURIZED_MS (180 s) como tope global:
                                                * inflado 20 s + desinflado 120 s = 140 s < 180 s */
#define NIBP_DEFLATE_END_MMHG         40.0f   /* fin del desinflado CONTROLADO: bajo la PAD normal-baja
                                                * (~60-70) ya no hay información oscilométrica útil. Al
                                                * llegar, se corta la válvula (NA -> abre del todo) y la
                                                * manga se vacía sola. Evita seguir gastando la válvula
                                                * energizada (el mayor consumo) hasta 5 mmHg.
                                                * Desde 180 -> 40 mmHg a 3 mmHg/s: ~50 s (simulación: 48-51 s). */
/* ---- Lazo de la válvula (PRS-4, plan §4.4, paso 9; controlador puro en nibp_algo.c) ---------------
 * Meta: bajar a NIBP_DEFLATE_RATE_TARGET (3,0 mmHg/s) constantes. Válvula NA: duty = % SELLADO (más duty =
 * desinflado MÁS LENTO).
 * Medición: regresión lineal sobre NIBP_DEFLATE_RATE_WINDOW_S (2 s) de la presión de manga, recalculada cada
 * NIBP_DEFLATE_CTRL_PERIOD_MS (200 ms), sobre la presión ya suavizada por el pasabajos de NIBP_PRESSURE_SMOOTH_HZ
 * (el mismo eje de presión de la envolvente; así se simuló y ajustó el lazo en tests/test_nibp_algo.c). De la
 * recta salen la tasa r y la presión actual P^ (valor de la recta en la última muestra). En régimen el pasabajos
 * no cambia la pendiente; solo retrasa P^ unos r x 0,53 s (~1,6 mmHg a 3 mmHg/s), irrelevante para duty0(P).
 * Ley de control PI (sin D) sobre el ERROR DE TASA e_r = r - r_ref (positivo = baja demasiado rápido):
 *     duty = duty0(P^) + Kp x e_r + Ki x integral(e_r dt)
 * La integral de e_r es exactamente P_ref(t) - P^, donde P_ref es una rampa de referencia que baja a r_ref:
 * así el término I se calcula sin acumular ruido de la tasa y corrige el desvío ACUMULADO de presión (el
 * promedio queda en la meta aunque duty0(P) esté mal calibrado). Kp = 2 %/(mmHg/s), Ki = 4 %/mmHg.
 * Transición suave inflado -> desinflado (sin sobrepaso de la tasa):
 *   - la válvula sale de la retención sellada (NIBP_DEFLATE_DUTY_MAX) y su duty cambia como máximo
 *     NIBP_DEFLATE_DUTY_SLEW_PCT_S por segundo;
 *   - la tasa de referencia sube de 0 a la meta en NIBP_DEFLATE_SOFTSTART_S.
 * Anti-windup: |P_ref - P^| <= NIBP_DEFLATE_I_LIMIT / Ki, y con el duty saturado el término I no crece hacia
 * la saturación.
 * Simulación (CALIBRACION_PRESION.md): tasa media a +-5 % de la meta con una válvula 0,5x a 2x más sensible que
 * la tabla duty0(P); con 2x o más aparece una oscilación de +-0,5-0,75 mmHg/s (bajar Ki si VT-07 la muestra).
 * TODO-CONFIRM con VT-07: tabla duty0(P) y límites. */
#define NIBP_DEFLATE_RATE_WINDOW_S    2       /* ventana de la regresión, s */
#define NIBP_DEFLATE_RATE_MIN_FILL_S  1       /* el lazo empieza a corregir con esto de ventana llena, s */
#define NIBP_DEFLATE_CTRL_PERIOD_MS   200     /* periodo de actualización del lazo */
#define NIBP_DEFLATE_RATE_TARGET      3.0f    /* meta, mmHg/s (decisión del equipo; el informe decía 2-3) */
#define NIBP_DEFLATE_RATE_FAST_MMHG_S 5.0f    /* sobre esto la lectura se marca "desinflado rápido" */
#define NIBP_DEFLATE_DUTY_MIN         5.0f    /* duty saturado, % sellado */
#define NIBP_DEFLATE_DUTY_MAX         98.0f
#define NIBP_DEFLATE_DUTY_SLEW_PCT_S  15.0f   /* cambio máximo del duty, %/s (transición suave): desde 98 % llega
                                               * a la zona de trabajo de la válvula a 10 Hz en ~2,5 s (el banco
                                               * parte directo en 70 %) */
#define NIBP_DEFLATE_SOFTSTART_S      3.0f    /* la tasa de referencia sube de 0 a la meta en este tiempo */
#define NIBP_DEFLATE_KP               2.0f    /* P: % de duty por mmHg/s de error de tasa */
#define NIBP_DEFLATE_KI               4.0f    /* I: % de duty por mmHg de error acumulado (= integral de e_r) */
#define NIBP_DEFLATE_I_LIMIT          40.0f   /* tope del término integral, % de duty (+-10 mmHg de desvío): margen
                                               * para que el lazo encuentre el punto de trabajo real de la
                                               * válvula aunque la tabla duty0(P) esté corrida */
/* duty0(P): duty inicial (% sellado) según la presión de manga, ASCENDENTE en P: {mmHg, %}. El caudal
 * crece con la presión, así que a más presión hace falta más duty para mantener la meta. Entre puntos
 * se interpola; fuera del rango se satura al primero/último. */
/* Tabla para la válvula a 10 Hz (NIBP_VALVE_PWM_HZ), derivada del banco de pruebas: 30 % de apertura (70 %
 * sellado) desinfla a 2 mmHg/s desde 160 mmHg, con caudal ~ apertura x sqrt(P). Para 3 mmHg/s eso pide ~45 %
 * de apertura a 160 mmHg y más a menor presión (cuanto menos presión, menos caudal). Simulación
 * (tests/test_nibp_algo.c): tasa media 2,87-3,10 mmHg/s con la válvula entre 0,75x y 2x de lo supuesto.
 * TODO-CONFIRM con VT-07. */
#define NIBP_DEFLATE_DUTY0_TABLE      { {40.0f, 20.0f}, {100.0f, 45.0f}, {160.0f, 57.0f}, {250.0f, 65.0f} }
/* Término temprano del desinflado (§4.4): amplitud < FRAC x máxima durante BEATS latidos seguidos Y
 * lectura ya válida. Ahorra ~10-20 s de válvula energizada. */
#define NIBP_EARLY_END_FRAC           0.40f
#define NIBP_EARLY_END_BEATS          5
/* Presión de manga suavizada (eje de presión de la envolvente y entrada de la regresión de la tasa): pasabajos RC
 * de 1er orden, tau = 0,53 s. Durante el desinflado a 3 mmHg/s el eje queda ~1,6 mmHg sobre la presión real. Se midió
 * (200 corridas, 50-90 lpm) compensarlo: la PAM pasa de +1,0..+2,0 a -0,5..+0,2 mmHg pero la PAS de -1,1..-0,1 a
 * -2,8..-1,7 mmHg. No se compensa: el sesgo es < 2 mmHg en todo y la calibración de las razones con VT-08 lo absorbe. */
#define NIBP_PRESSURE_SMOOTH_HZ       0.3f

/* ---- Auto-cero por ciclo (plan §3.2/§4.5, paso 8) ----------------------------------------------
 * Con riel ON, válvula sin energía (abierta) y bomba parada: se descartan NIBP_SENSOR_SETTLE_MS (transitorio del
 * pasa-banda AC al activar los canales) y se promedian NIBP_ZERO_MS de DC -> zero_code. El cero medido se usa
 * SIEMPRE, valga lo que valga (80 mV, 300 mV...): no hay ventana de aceptación ni piso, y ningún valor del cero
 * detiene el ciclo. Queda registrado en la SD (evento SDF_EVT_SENSOR, en mmHg respecto de NIBP_CAL_ZERO_MV). */
#define NIBP_SENSOR_SETTLE_MS         3000
#define NIBP_ZERO_MS                  1000

/* Estimación online (nibp_algo.c, paso 7). La separación mínima entre extremos son 0,2 s. */
#ifndef NIBP_ENV_SMOOTH_N
#define NIBP_ENV_SMOOTH_N             1       /* 1 = sin suavizar (idéntico al informe); 3 si VT-08 muestra máximos espurios
                                               * (con 1 el primer cruce es sensible a una oscilación espuria). TODO-CONFIRM VT-08 */
#endif
#define NIBP_MIN_BEATS                8
#define NIBP_MIN_SIDE_POINTS          3
#define NIBP_PULSE_PRESSURE_MIN       15.0f
#define NIBP_PULSE_PRESSURE_MAX       120.0f
#define NIBP_MIN_PEAK_SEP_SAMPLES     ((NIBP_SAMPLE_RATE_HZ * 2) / 10)

/* ---- Falla del sistema de actuación (única comprobación, y solo AL TERMINAR el ciclo) --------------------
 * Durante el ciclo NO hay detectores: ni salud del sensor, ni bomba sin avance, ni fuga, ni válvula que no libera
 * o no regula. Nada de eso corta ni alarga una medición: el ciclo siempre recorre auto-cero, inflado, retención y
 * desinflado, y lo único que lo detiene es la presión máxima (NIBP_MAX_PRESSURE_MMHG, por software y por hardware).
 * Al terminar, si la presión máxima alcanzada en el inflado no llegó a NIBP_ACT_FAULT_MIN_RISE_MMHG sobre el cero
 * (como con la válvula abierta, la bomba parada o la manga desconectada), se informa «falla del sistema de
 * actuación»: alarma 0x14, evento en la SD y resultado NIBP_RES_ACT_FAULT hacia el Nodo. La alarma se da por
 * terminada con el siguiente ciclo en que la presión sí sube. */
#define NIBP_ACT_FAULT_MIN_RISE_MMHG  20.0f
/* Retención entre el inflado y el desinflado: bomba parada y válvula sellada, solo para que pase el rebote del
 * paro de la bomba antes de empezar a regular. No se juzga nada. */
#define NIBP_HOLD_SETTLE_MS           500
/* Calidad (plan §4.8): tres lecturas INVÁLIDAS seguidas levantan 0x12; una sola no levanta nada. */
#define NIBP_QUALITY_ALARM_STREAK     3

/* Coherencia del ciclo (plan §3.2/§4.3/§4.4): falla la compilación si alguien rompe un margen. */
BUILD_ASSERT(NIBP_INFLATE_TIMEOUT_MS + NIBP_HOLD_SETTLE_MS + NIBP_DEFLATE_TIMEOUT_MS < NIBP_CUFF_MAX_PRESSURIZED_MS,
	     "inflado + retención + desinflado máximos deben caber en los 180 s de manga presurizada (PRS-4)");
BUILD_ASSERT((int)(NIBP_INFLATE_MAX_MMHG + 35.0f) <= (int)NIBP_MAX_PRESSURE_MMHG,
	     "el tope de inflado debe quedar >= 35 mmHg bajo la presión máxima (plan §4.3)");
BUILD_ASSERT((int)NIBP_INFLATE_MIN_MMHG <= (int)NIBP_INFLATE_FIRST_TARGET_MMHG &&
	     (int)NIBP_INFLATE_FIRST_TARGET_MMHG <= (int)NIBP_INFLATE_MAX_MMHG,
	     "NIBP_INFLATE_FIRST_TARGET_MMHG fuera de [MIN, MAX]");
BUILD_ASSERT(NIBP_DEFLATE_RATE_WINDOW_S * NIBP_SAMPLE_RATE_HZ <= 160 &&
	     NIBP_DEFLATE_RATE_MIN_FILL_S <= NIBP_DEFLATE_RATE_WINDOW_S,
	     "la ventana de regresión excede NIBP_ALGO_SLOPE_MAX (nibp_algo.h)");
BUILD_ASSERT((int)NIBP_DEFLATE_DUTY_MIN < (int)NIBP_DEFLATE_DUTY_MAX && (int)NIBP_DEFLATE_DUTY_MAX < 100,
	     "el duty de la válvula debe quedar dentro de (0, 100) %");
#define NIBP_MIN_PEAK_AMPLITUDE       (2.0f * ADC_SCALE_VS_12BIT)    /* cuentas ADC p-p mínimas para aceptar un
                                                * latido en la envolvente (rechazo de ruido);
                                                * TODO-CONFIRM con VT-08 */

/* ---- Árbitro del bus I2C (i2c_bus.c) ---------------------------------------
 * Prioridad de acceso al bus:  1) OLED   2) tareas periódicas (RTC, ADC).
 * Entre las tareas periódicas que coinciden en el tiempo decide un esquema
 * "rate-monotonic": gana la de MENOR período (RTC 10 s antes que batería
 * 10 min); la otra corre inmediatamente después (cada tarea dura ~1-30 ms). */
#define I2C_BUS_MAX_TASKS             4
#define I2C_BUS_LOW_LOCK_TIMEOUT_MS   2000    /* máx. espera de RTC/ADC por el bus (OLED ocupado) */
#define I2C_BUS_TASK_MAX_LATE_MS      5000    /* tarea atrasada más que esto se promueve
                                                * (anti-inanición de la de período largo) */

#define RTC_PROGRAM_RETRIES           3       /* intentos de escritura + verificación del DS3231 al iniciar */
#define RTC_PROGRAM_RETRY_MS          20      /* espera entre intentos */
#define RTC_VERIFY_TOLERANCE_S        2       /* diferencia máxima aceptada entre lo escrito y lo leído */
#define RTC_RESYNC_PERIOD_MS          10000   /* resincroniza la caché desde el DS3231 cada 10 s;
                                                * entre lecturas se extrapola con k_uptime (sin
                                                * I2C en el camino de 250 Hz del ECG) */

#define BATTERY_SAMPLE_PERIOD_MS      600000  /* PWR-2: una lectura cada 10 min (ventana breve) */
#define BATTERY_START_SAMPLE_DELAY_MS 10      /* lectura inmediata al iniciar la sesión (session.c): sin ella el
                                                * dashboard mostraría "--" hasta 10 min */
#define BATTERY_START_CHECK_MAX_AGE_MS 600000 /* una lectura más vieja que esto no sirve para rechazar un inicio
                                                * (la batería solo se mide con la sesión iniciada) */
#define BATTERY_NO_DATA               0xFF    /* battery_pct sin dato (Reposo: el bus I2C no tiene alimentación) */
/* Asentamiento del divisor tras poner P1.00 en alto. En la PCB v2 el nodo Batt (AIN0 del ADS) tiene C1 = 100 nF
 * contra R13 200k / R14 100k: tau = (200k || 100k) x 100 nF = 6,7 ms, y C1 parte descargado en cada medición
 * (con P1.00 en bajo se vacía por R14). Con los 5 ms de antes se leía ~55 % de la tensión real (un pack de
 * 8,2 V daba ~4,5 V = 0 %) y el inicio se cancelaba por «batería crítica».
 * Se espera 1 s (150 tau): sobra aunque C1 se haya montado de otro valor (hasta ~1,5 uF sigue quedando en
 * >= 5 tau). La espera NO bloquea el bus I2C: la tarea de batería enciende el divisor, vuelve al árbitro pidiendo
 * que la llamen en BATTERY_SETTLE_MS y recién entonces convierte (battery_monitor.c). Los pedidos bajo demanda
 * (inicio del monitoreo y antes de cada ciclo NIBP) esperan hasta su plazo, que cubre esto con margen. */
#define BATTERY_DIV_TAU_US            6667    /* (R13 || R14) x C1, solo informativo */
#define BATTERY_SETTLE_MS             1000
#define BATTERY_CONFIRM_INTERVAL_MS   1000    /* re-lecturas de confirmación bajo el umbral: con
                                                * período de 10 min NO se puede esperar al
                                                * siguiente ciclo para confirmar el apagado */
#define BATTERY_DEFER_RETRY_MS        5000    /* no se mide con bomba/válvula activas (hundimiento
                                                * del pack): se reintenta cada 5 s ... */
#define BATTERY_DEFER_MAX_TRIES       24      /* ... hasta 2 min, luego se mide igual */
#define BATTERY_ERROR_RETRY_MS        30000   /* error de bus/ADC o lectura implausible */
#define BATTERY_PLAUSIBLE_MIN_V       4.0f    /* con el MCU vivo el pack no puede estar bajo esto
                                                * (BMS corta a 4.8-5.2 V): menos = falla de medición,
                                                * NO apagado seguro */
#define BATTERY_PLAUSIBLE_MAX_V       9.0f    /* un pack 2S cargado da 8.4 V; sobre 9.0 V = falla de medición */
#define BATTERY_EMPTY_PACK_V          6.0f    /* 0 % de carga: 6.0 V de pack (2S, 3.0 V/celda). Coincide con
                                                * BATTERY_SHUTDOWN_PACK_V y con el primer punto de la LUT */
#define BATTERY_FULL_PACK_V           8.4f    /* 100 % de carga: 8.4 V de pack (2S, 4.2 V/celda) */
#define BATTERY_SHUTDOWN_PACK_V       6.0f    /* PWR-6: el Apagado Seguro se dispara cuando el pack,
                                                * YA CALIBRADO, cae POR DEBAJO de 6.0 V (VT-22: +-50 mV) */
#define BATTERY_ALARM_HYST_PCT        5       /* 0x11: se levanta con % <= umbral y se limpia con
                                                * % >= umbral + 5 (evita oscilar alrededor del umbral) */
#define BATTERY_DIVIDER_RATIO         3.0f    /* (R1+R2)/R2 del divisor resistivo (esquemático final):
                                                * 9.0 V -> 3.0 V, dentro de +-4.096 V del PGA del ADS1115 */

/* Calibración de 2 puntos del canal de batería (VT-22):  V_pack = GANANCIA * V_crudo + OFFSET,
 * con V_crudo = V_ADC * BATTERY_DIVIDER_RATIO. En banco, con una fuente y un multímetro de
 * referencia, se aplican dos tensiones al pack: REF (lo que marca el multímetro) y MEAS (lo que
 * reporta el firmware con ganancia 1 y offset 0; aparece en el log como "crudo", y es el «v_pack» del
 * firmware de banco con «Relación del divisor» = 3,0). Se completan los 4 valores de abajo y la
 * ganancia/offset se calculan solos. P1 y P2 deben estar a 1 V o más (BUILD_ASSERT en
 * battery_monitor.c), idealmente cerca de ~6,0 V y ~8,4 V. Con puntos cercanos la pendiente es ruido de
 * cuantización (el ADS1015 cuenta de a 6 mV de pack): en ese caso se calibra solo la GANANCIA, con
 * P1 = 0/0 y P2 = el promedio de las lecturas.
 *
 * PCB v2, 9 dic 2026 (banco, multímetro en el pack):
 *   crudo 7,996 V -> real 8,152 V   y   crudo 7,984 V -> real 8,138 V   (razones 1,0195 y 1,0193).
 *   Puntos a 12 mV entre sí: solo ganancia, P2 = promedio (7,990 V -> 8,145 V): ganancia 1,0194, offset 0. */
#define BATTERY_CAL_P1_REF_V          0.0f    /* punto bajo: tensión real (multímetro); 0/0 = solo ganancia */
#define BATTERY_CAL_P1_MEAS_V         0.0f    /* punto bajo: tensión que reporta el firmware sin calibrar */
#define BATTERY_CAL_P2_REF_V          8.145f  /* punto alto: tensión real (multímetro) */
#define BATTERY_CAL_P2_MEAS_V         7.990f  /* punto alto: tensión que reporta el firmware sin calibrar */
#define BATTERY_CAL_GAIN              ((BATTERY_CAL_P2_REF_V - BATTERY_CAL_P1_REF_V) / \
				       (BATTERY_CAL_P2_MEAS_V - BATTERY_CAL_P1_MEAS_V))
#define BATTERY_CAL_OFFSET_V          (BATTERY_CAL_P1_REF_V - BATTERY_CAL_GAIN * BATTERY_CAL_P1_MEAS_V)

/* ADC externo ADS1115 (I2C, TI, 16 bit; ver BATTERY_ADC_MODEL). Config: single-shot, AIN0 vs GND, PGA +-4.096 V
 * (LSB = 125 uV; el divisor entrega <= 3.0 V), 128 SPS, comparador off.
 *   bits: OS=1 | MUX=100 | PGA=001 | MODE=1 | DR=100 | COMP=00011  => 0xC383 */
#define BATTERY_ADS_CONFIG            0xC383
#define BATTERY_ADS_LSB_MV            0.125f
#define BATTERY_ADS_FIRST_WAIT_MS     9       /* 1/128 SPS = 7.8 ms */
#define BATTERY_ADS_POLL_MS           2
#define BATTERY_ADS_POLL_MAX          10
#define BATTERY_SHUTDOWN_CONFIRM_N    3       /* lecturas consecutivas bajo el umbral antes
                                                * de forzar el Apagado Seguro (irreversible):
                                                * evita apagar por el hundimiento transitorio
                                                * del pack al arrancar la bomba */

#define WATCHDOG_TIMEOUT_MS           2000    /* Sección "Hardware, Firmware y
                                                * Robustez Embebida": límite de 2 s */
#define WATCHDOG_FEED_PERIOD_MS       500     /* el hilo supervisor evalúa 4 veces
                                                * dentro de la ventana de 2 s */
#define WATCHDOG_THREAD_STALE_MS      3000    /* si un hilo crítico no "marca
                                                * latido" en 3 s, se considera
                                                * colgado y NO se alimenta el WDT
                                                * (fuerza el reset por hardware) */

#define HEARTBEAT_BLE_TIMEOUT_MS      10000   /* ALM_PERDIDA_COMMS: MON-5 */

/* ---- Almacenamiento en microSD (storage_sd.c; formato en sd_format.h) ------------
 * Tres colas hacia el hilo SD, que es el único dueño del archivo:
 *   datos    STORAGE_QUEUE_ITEMS ítems de 112 B: bloques de 50 muestras crudas de ECG (200 ms) y grupos de
 *            SD_PRESSURE_ITEM_SAMPLES pares DC/AC de presión (200 ms). 24 ítems = 4.8 s de colchón ante
 *            una pausa larga de la tarjeta.
 *   eventos  STORAGE_EVENT_QUEUE_ITEMS ítems de 16 B, aparte para que una alarma o un resultado NIBP no
 *            quede detrás de bloques de ECG ni se pierda con la cola de datos llena.
 *   comandos STORAGE_CMD_QUEUE_ITEMS (OPEN, CLOSE, RETRY). */
#define STORAGE_QUEUE_ITEMS           24
#define STORAGE_EVENT_QUEUE_ITEMS     16
#define STORAGE_CMD_QUEUE_ITEMS       4
#define SD_SYNC_PERIOD_MS             5000    /* fs_sync cada 5 s (un corte súbito pierde como máximo ~6 s) */
#define SD_RETRY_MS                   30000   /* en ERROR: una reapertura cada 30 s (por si se reinsertó la tarjeta) */
#define SD_REOPEN_MAX                 2       /* tras un error de escritura: cierre forzado y reapertura, hasta 2 veces */
#define SD_ERASE_TIMEOUT_MS           60000   /* borrado de la microSD desde el Nodo (Reposo): tope de todo el borrado */
#define SD_ERASE_MAX_FILES            4096    /* tope de archivos borrados por pedido (defensa ante un directorio corrupto) */
#define SD_MIN_FREE_MB                60      /* menos espacio libre al abrir -> evento y alarma 0x17 (una sesión son ~45 MB) */
/* Apertura al iniciar la sesión: la tarjeta acaba de recibir VCC y algunas (en especial las SDSC de <= 2 GB)
 * tardan en aceptar la inicialización o fallan el primer intento. Se reintenta la apertura completa (deinit,
 * SPI suspendido y reanudado, init, mount) hasta SD_OPEN_ATTEMPTS veces, separadas SD_OPEN_RETRY_MS, ANTES de
 * pasar a ERROR y levantar 0x17. La etapa y el código del último fallo quedan en el log y en el evento
 * SDF_SD_ERROR (se escribe en cuanto la SD vuelve). */
#define SD_OPEN_ATTEMPTS              4
#define SD_OPEN_RETRY_MS              750
#define SD_FILE_MAX_SEQ               99      /* un archivo por sesión: YYMMDDnn.BIN, nn = 01..99 */
#define SD_EVENT_GROUP_MS             5000    /* los eventos no críticos se agrupan hasta 5 s o hasta llenar la trama */
#define SD_PARTIAL_FLUSH_MS           1000    /* sin datos nuevos durante este tiempo se escribe la trama parcial */

/* Presión hacia la SD. El productor (hilo NIBP) entrega GRUPOS de SD_PRESSURE_ITEM_SAMPLES pares DC/AC de 50 Hz
 * (200 ms) y el hilo SD los acumula hasta SD_PRS_GROUPS_PER_FRAME grupos (120 pares = 2.4 s) por trama de
 * 512 B; la trama se escribe antes si el ciclo termina (marca de fin de ciclo) o si hay un salto de índice.
 * El formato admite hasta 124 pares por trama (sd_format.h). */
#define SD_PRESSURE_ITEM_SAMPLES      10
#define SD_PRS_GROUPS_PER_FRAME       12

/* ---- Transferencia del histórico de la SD al Nodo (SINCRONIZACION_HISTORICO.md) --------------------
 * El Nodo pide tramas del archivo en curso (SD_Sync_Request) y el Holter las devuelve tal cual (512 B con su
 * CRC) troceadas en notificaciones de SD_Sync_Data. Prioridad MÍNIMA en todo el camino:
 *   - el hilo SD lee una trama solo si su cola de datos tiene <= SD_SYNC_MAX_DATA_BACKLOG ítems (la escritura
 *     de la sesión manda) y si hay lugar en la cola hacia BLE;
 *   - el hilo de envío (PRIO_SD_SYNC_THREAD) es el de menor prioridad del sistema y mantiene a lo sumo
 *     SD_SYNC_MAX_INFLIGHT notificaciones sin confirmar, para dejar buffers ATT a la telemetría en vivo y a
 *     las alarmas;
 *   - SD_SYNC_MAX_BYTES_S acota el caudal (0 = sin tope). */
#define SD_SYNC_MAX_FRAMES_PER_REQ    16      /* tramas por pedido (8 KB) */
#define SD_SYNC_QUEUE_FRAMES          4       /* tramas leídas en espera de envío (~2 KB de RAM) */
#define SD_SYNC_MAX_DATA_BACKLOG      4       /* con más ítems que esto en la cola de datos de la SD no se lee */
#define SD_SYNC_MAX_INFLIGHT          2       /* notificaciones de SD_Sync_Data sin confirmar */
#define SD_SYNC_MAX_BYTES_S           0       /* tope de caudal, B/s (0 = el que dé el enlace) */
#define SD_SYNC_CHUNK_HDR             11      /* [tag u8][trama u32][offset u16][rango u32] */
#define SD_SYNC_POLL_MS               10      /* periodo del hilo SD mientras hay un pedido pendiente */
/* Copia PRIORITARIA de lo que no es ECG (encabezado, presión, eventos, cierre): el hilo SD anota en RAM el número
 * de cada trama no-ECG que escribe, y el Nodo pide primero esas tramas por su RANGO en el índice (pedido op 2),
 * antes de seguir con el ECG en orden. Así la presión y los eventos llegan completos al navegador aunque el ECG
 * atrasado tarde horas. Una sesión de 24 h tiene ~1 100 tramas de presión y ~300-500 de eventos: 4096 entradas
 * (16 KB) cubren ~2,5 días. Si se llena, lo que sigue llega igual con el ECG (en orden). */
#define SD_PRIO_INDEX_MAX             4096

/* Versión del firmware que queda grabada en el encabezado de cada archivo de la SD. */
#define HOLTER_FW_MAJOR               2
#define HOLTER_FW_MINOR               5
#define HOLTER_FW_PATCH               0

/* ============================================================================
 *  5) UMBRALES DE ALARMA POR DEFECTO. Se usan solo hasta
 *     que nvs_thresholds_init() cargue valores persistidos; a partir de ahí
 *     el shadow en RAM (g_thresholds) es la única fuente consultada.
 * ============================================================================ */
#define DEFAULT_HR_TACHY_BPM       120.0f   /* 0x01, rango 60-250 lpm */
#define DEFAULT_HR_BRADY_BPM       40.0f    /* 0x02, rango 20-100 lpm */
#define DEFAULT_SBP_HIGH_MMHG      180.0f   /* 0x03, rango 80-250 mmHg, criterio PAS >= umbral */
#define DEFAULT_DBP_HIGH_MMHG      110.0f   /* 0x04, rango 30-150 mmHg, criterio PAD >= umbral */
#define DEFAULT_SBP_LOW_MMHG       90.0f    /* 0x05, rango 40-120 mmHg, criterio PAS <= umbral */
#define DEFAULT_BATT_LOW_PCT       15.0f    /* 0x11, rango 5-50 %, criterio batería <= umbral */
/* Todos los umbrales son enteros. Los rangos y el orden entre umbrales (bradicardia < taquicardia,
 * PAS baja < PAS alta) viven en nvs_thresholds.c; el Nodo tiene la misma tabla (alarm_table.cpp). */

/* ---- Histéresis y re-armado de alarmas -------------------------------------
 * Una alarma se LEVANTA al cruzar el umbral y solo se DA POR TERMINADA cuando el valor
 * vuelve al lado sano MÁS este margen (evita que un valor oscilando sobre el umbral la
 * levante y limpie en cada latido). Cada vez que la condición vuelve a la normalidad y luego
 * reaparece, la alarma se levanta (y se notifica: BLE, buzzer, SD) UNA vez más, SIEMPRE y con
 * independencia de si el Nodo envió o no el ACK: ver alarm_manager.c. */
#define ALARM_HYST_HR_BPM          5.0f   /* FC: taqui limpia bajo (umbral-5); bradi limpia sobre (umbral+5) */
#define ALARM_HYST_BP_MMHG         5.0f   /* PAS/PAD: limpia bajo (umbral-5) */

/* ============================================================================
 *  6) CÓDIGOS DE ALARMA
 * ============================================================================ */
#define ALM_TAQUICARDIA        0x01
#define ALM_BRADICARDIA        0x02
#define ALM_SBP_ALTA           0x03
#define ALM_DBP_ALTA           0x04  /* PAD alta (criterio PAD >= umbral) */
#define ALM_SBP_BAJA           0x05  /* hipotensión (criterio PAS <= umbral) */
/* 0x06 SIN USO: era la alarma manual del paciente (botón SW1). La interfaz ya no tiene botones. */
#define ALM_LEAD_OFF           0x10
#define ALM_BATERIA_BAJA       0x11
#define ALM_MALA_CALIDAD       0x12
#define ALM_SOBREPRESION       0x13
#define ALM_FALLA_ACTUADOR     0x14
#define ALM_PERDIDA_COMMS      0x15  /* generada localmente: enlace BLE caído más de
                                       * HEARTBEAT_BLE_TIMEOUT_MS durante una sesión; se
                                       * da por terminada al reconectar (ble_gatt.c) */
#define ALM_MANGA_PRESURIZADA  0x16  /* manga presurizada más de NIBP_CUFF_MAX_PRESSURIZED_MS (PRS-4) */
#define ALM_FALLA_SD           0x17  /* técnica: la SD no monta, falla una escritura o falta la tarjeta
                                       * durante una sesión */

/* ============================================================================
 *  6b) PARÁMETROS DEL MODO TÉCNICO (sección de presión)
 * ============================================================================
 *  Viajan por la misma característica que los umbrales de alarma (Threshold_Setup: [código u8][valor f32],
 *  siempre un ENTERO) y se guardan en flash igual que ellos (nvs_thresholds.c, shadow en RAM g_tech). El hilo
 *  NIBP los toma al EMPEZAR cada ciclo: un cambio nunca altera un ciclo en curso. La misma tabla (códigos,
 *  rangos y valores por defecto) está en el Nodo (alarm_table.cpp). Los códigos no chocan con los de alarma.
 *
 *    0x40 polaridad del pin de la válvula   0 = normal, 1 = invertida            defecto NIBP_VALVE_PWM_INVERTED
 *    0x41 umbral sistólico                  30-95 % de la amplitud máxima         defecto 70
 *    0x42 umbral diastólico                 30-95 % de la amplitud máxima         defecto 65
 *    0x43 calibración: mV en el cero        0-3000 mV (referencia, 0 mmHg)        defecto NIBP_CAL_ZERO_MV
 *    0x44 calibración: mV del punto alto    20-3300 mV                            defecto NIBP_CAL_SPAN_MV
 *    0x45 calibración: mmHg del punto alto  50-300 mmHg                           defecto NIBP_CAL_SPAN_MMHG
 *    0x46 intervalo de presión de día       5, 6, 10, 12, 15, 20, 30 o 60 min     defecto NIBP_PERIOD_DAY_MIN
 *
 *  Calibración: pendiente = (0x45) / ((0x44) - (0x43)) mmHg por mV. El cero REAL se mide solo en cada ciclo
 *  (auto-cero); 0x43 es solo el extremo bajo de la recta. Se exige (0x44) >= (0x43) + TECH_CAL_MIN_SPAN_MV. */
#define TECH_VALVE_INVERTED    0x40
#define TECH_SBP_RATIO_PCT     0x41
#define TECH_DBP_RATIO_PCT     0x42
#define TECH_CAL_ZERO_MV       0x43
#define TECH_CAL_SPAN_MV       0x44
#define TECH_CAL_SPAN_MMHG     0x45
#define TECH_NIBP_PERIOD_MIN   0x46
#define TECH_CAL_MIN_SPAN_MV   20      /* separación mínima entre los dos puntos de la recta, mV */
#define TECH_RATIO_MIN_PCT     30
#define TECH_RATIO_MAX_PCT     95

/* ============================================================================
 *  7) FILTROS DIGITALES (online, tiempo real). Coeficientes calculados en
 *     filters.h/.c; acá solo las frecuencias de corte, órdenes y nº de coeficientes.
 * ============================================================================ */
/* ---- Cadena de filtrado del ECG (ecg_analysis.c), fs = ECG_SAMPLE_RATE_HZ ----
 *   crudo -> notch(es) de red -> pasaaltos IIR 2º orden -> FIR pasabajos (ventana de Hamming)
 * Banda útil resultante ~7-24 Hz: es la señal de DETECCIÓN (onda R, FC, calidad). NO es la que se
 * grafica en el dashboard del Nodo: esa sale de una segunda rama (ver "Rama de telemetría" abajo).
 *
 * 1) Notch de red eléctrica (Chile: 50 Hz). ECG_NOTCH_SECTIONS biquads en cascada, el k-ésimo en
 *    k*ECG_NOTCH_F0_HZ (2 secciones = 50 y 100 Hz; los armónicos 150/200/300/350 Hz se pliegan a
 *    50/100 Hz al muestrear a 250 Hz). Q bajo = notch ancho: tolera que la tasa real de muestreo
 *    derive (sin HFXO el RC interno deriva hasta ~1.5 %, o sea la red aparece a ~49.3-50.8 Hz). */
#define ECG_NOTCH_F0_HZ                50.0f
#define ECG_NOTCH_SECTIONS             2
#define ECG_NOTCH_Q                    4.0f   /* ancho -3 dB = f0/Q = 12.5 Hz; a 24 Hz pierde ~0.1 dB */
/* 2) Pasaaltos Butterworth de 2º orden (quita línea base/DC). */
#define ECG_HP_CUTOFF_HZ               7.0f
/* 3) FIR pasabajos: ECG_FIR_LP_TAPS muestras usadas EXCLUSIVAMENTE por este filtro (orden 49).
 *    Corte de diseño (-6 dB) 25 Hz => ~-3 dB en ~23 Hz; >60 dB de atenuación desde 40 Hz.
 *    Retardo de grupo (TAPS-1)/2 = 24.5 muestras = 98 ms (la forma de onda del dashboard y la
 *    detección de R llegan ~0.1 s después; la FC no cambia). Máx. FIR_LP_MAX_TAPS (filters.h). */
#define ECG_FIR_LP_TAPS                50
#define ECG_FIR_LP_CUTOFF_HZ           25.0f
/* La señal filtrada por la cadena queda centrada en 0 (sin componente DC). Para enviarla por
 * Fast_Telemetry como uint16 sin recortar la mitad negativa, se le suma este desplazamiento
 * (mitad de escala del ADC). */
#define ECG_TELEMETRY_OFFSET_CODE      ((ADC_MAX_CODE + 1) / 2)

/* ---- Rama de telemetría (señal que se envía por Fast_Telemetry y grafica el Nodo) ----
 *   crudo - DC inicial -> pasaaltos 2º orden 0.5 Hz -> FIR pasabajos (ventana de Hamming) 40 Hz
 * El informe fija 0.5-40 Hz para el ECG visible (ondas P y T y segmento ST). La rama de DETECCIÓN
 * (7-25 Hz, arriba) deforma esas ondas, por eso no se usa para graficar. Mismo retardo de grupo
 * (TAPS-1)/2 muestras. El notch de red no hace falta: el FIR da >40 dB desde 50 Hz (lo verifica
 * tests/test_ecg_analysis.c). La SD guarda la señal CRUDA, así que el análisis offline no depende
 * de ninguna de las dos ramas. */
#define ECG_DISP_HP_CUTOFF_HZ          0.5f
#define ECG_DISP_FIR_TAPS              50
#define ECG_DISP_FIR_CUTOFF_HZ         40.0f
BUILD_ASSERT(ECG_DISP_FIR_TAPS >= 3, "ECG_DISP_FIR_TAPS demasiado chico");
#define NIBP_IIR_BANDPASS_LOW_HZ       0.5f   /* ruta AC, aísla oscilaciones */
#define NIBP_IIR_BANDPASS_HIGH_HZ      5.0f

/* Detector de onda R por derivada con umbral adaptativo al PICO del QRS (ver detect_r_wave en
 * ecg_analysis.c) y estimador de FC por mediana de R-R (hr_on_beat). */
#define ECG_R_WAVE_REFRACTORY_SAMPLES  50     /* 200 ms a 250 Hz. |derivada| tiene picos en la
                                                * subida Y la bajada de la R (~20-40 ms): un
                                                * refractario de 20 ms contaría cada latido doble
                                                * y la FC saldría absurda. 200 ms es el refractario
                                                * fisiológico estándar. */
#define ECG_R_PEAK_WINDOW_SAMPLES      20     /* 80 ms: ventana donde se busca el pico de derivada
                                                * del QRS (debe ser < refractario) */
#define ECG_R_LEARN_SAMPLES            (2 * ECG_SAMPLE_RATE_HZ)  /* 2 s sin detectar al iniciar: absorbe
                                                * el transitorio de arranque del analógico */
#define ECG_R_THRESHOLD_FRAC           0.4f   /* umbral = 40 % del pico medio de derivada de los QRS */
#define ECG_R_SPK_ALPHA                0.25f  /* peso del último pico en el promedio móvil */
#define ECG_R_NOISE_K                  8.0f   /* el umbral nunca baja de K x (|derivada| media entre latidos) */
#define ECG_R_SEARCHBACK_SAMPLES       (2 * ECG_SAMPLE_RATE_HZ)  /* sin latido por 2 s: el pico medio se
                                                * divide por 2 cada 1 s (recupera pérdidas de amplitud) */
#define ECG_R_WAVE_MIN_THRESHOLD       (4.0f * ADC_SCALE_VS_12BIT)   /* piso absoluto del umbral (cuentas
                                                * ADC/muestra); el piso real lo fija ECG_R_NOISE_K x ruido
                                                * medido. TODO-CONFIRM con VT-04 */
#define ECG_HR_MIN_BPM                 20     /* FC fuera de [20, 300] se descarta */
#define ECG_HR_MAX_BPM                 300

/* Integridad de la señal (ecg_analysis.c). Toda condición que vuelva inutilizable la señal reinicia
 * la cadena de filtros y el detector (reaprenden ECG_R_LEARN_SAMPLES) e invalida la FC:
 *   - electrodo suelto (g_telemetry.electrode_status != 0),
 *   - saturación sostenida (ECG_SAT_BLANK_MS seguidos a menos de ECG_SAT_MARGIN_MV de un riel; el pico de un
 *     QRS alto que toca el tope no cuenta),
 *   - salto de una muestra a la siguiente mayor que ECG_STEP_BLANK_MV en el pin del ADC (un QRS
 *     no puede subir tanto en 4 ms; con ganancia 100 del AD8232 equivale a ~10 mV; ocurre al
 *     reconectar un electrodo). Sin este reinicio el transitorio del filtro pasa-altos genera
 *     latidos falsos durante varios segundos. TODO-CONFIRM con VT-04. */
#define ECG_STEP_BLANK_MV              1000
#define ECG_STEP_BLANK_CODES           ((ECG_STEP_BLANK_MV * (ADC_MAX_CODE + 1)) / ADC_FULL_SCALE_MV)
/* Sin latidos por este tiempo la FC publicada deja de ser vigente (se pone en 0). Cubre una FC de
 * 20 lpm (R-R de 3 s) con el doble de margen. */
#define ECG_HR_STALE_MS                6000
#define ECG_HR_STALE_SAMPLES           ((ECG_HR_STALE_MS * ECG_SAMPLE_RATE_HZ) / 1000)

/* FC = mediana de los últimos ECG_HR_MEDIAN_BEATS intervalos R-R (máx. 9); no se publica hasta
 * tener 3. Un R-R fuera de [LOW, HIGH] x mediana se descarta (latido espurio o perdido); si se
 * repite ECG_RR_OUTLIER_RESET veces seguidas se acepta como cambio real de ritmo. */
#define ECG_HR_MEDIAN_BEATS            5
#define ECG_RR_OUTLIER_LOW             0.6f
#define ECG_RR_OUTLIER_HIGH            1.6f
#define ECG_RR_OUTLIER_RESET           3
/* Persistencia de las alarmas de FC, medida en LATIDOS CONSECUTIVOS con la FC (mediana de 5 R-R, se
 * actualiza en cada latido) más allá del umbral. Equivale a un tiempo: N = segundos x umbral / 60
 * (redondeado hacia arriba, mínimo ECG_HR_ALARM_MIN_BEATS), así que si el cuidador cambia el umbral
 * el equivalente en tiempo se mantiene. Con los umbrales por defecto: 60 latidos de taquicardia
 * (120 lpm x 30 s) y 7 de bradicardia (40 lpm x 10 s). La cuenta se reinicia si la FC vuelve al lado
 * sano, si se invalida (sin latidos, electrodo suelto, señal blanqueada) o si termina la sesión.
 * A una FC más alta que el umbral la alarma sale antes (a 180 lpm, 60 latidos son 20 s). */
#define ECG_TACHY_SUSTAIN_S            30
#define ECG_BRADY_SUSTAIN_S            10
#define ECG_HR_ALARM_MIN_BEATS         3

/* ---- Alarma 0x12 por ruido (ecg_analysis.c) ----
 * Métrica de VENTANA, no de muestra: el detector de R ya estima el pico medio de derivada de los QRS
 * (spk) y el nivel de |derivada| ENTRE latidos (nrm). Cuando spk/nrm cae bajo ECG_Q_SNR_MIN ningún QRS
 * sobresale del ruido y la FC deja de ser confiable. El cociente no depende de la ganancia: con la
 * cadena real y ruido blanco la detección se pierde en spk/nrm ~ 6 (amplitudes de R de 600 a 5000
 * códigos), y una señal útil da 20-60 (tests/test_ecg_analysis.c, barrido "sweep").
 * Para que la condición no se reinicie con una sola muestra buena se usa un acumulador con fuga:
 * +1 por muestra ruidosa, -1 por muestra sana, acotado a [0, ventana]. Sube la alarma al llegar a
 * ECG_Q_NOISE_WINDOW_S y se retira tras ECG_Q_CLEAR_S de señal sana. Durante el aprendizaje del
 * detector (2 s tras cada reinicio) el acumulador queda congelado, salvo la retención posterior a
 * un salto brusco o a una muestra saturada: con interferencia fuerte esos eventos reinician el
 * detector una y otra vez y spk/nrm nunca llega a medirse, así que tras cada uno se cuenta
 * ECG_Q_HOLD_MS (= el aprendizaje del detector) como ruidoso.
 * ECG_Q_NRM_MIN: con |derivada| entre latidos bajo este piso (línea plana) no hay ruido que
 * juzgar; falta de señal ya la cubren lead-off y la FC vencida. TODO-CONFIRM con VT-01..05. */
#define ECG_Q_SNR_MIN                  6.0f
#define ECG_Q_NRM_MIN                  (ECG_R_WAVE_MIN_THRESHOLD / ECG_R_NOISE_K)
/* Conservadora: solo ruido que dura (10 s netos en el acumulador con fuga); se retira con 3 s de señal sana. */
#define ECG_Q_NOISE_WINDOW_S           10
#define ECG_Q_CLEAR_S                  3
/* Saturación (ecg_analysis.c): margen a cada riel (la salida del AD8232 no llega al riel; TODO-CONFIRM con una
 * captura cruda en VT-04) y duración mínima para considerarla saturación y no el pico de un QRS alto. */
#define ECG_SAT_MARGIN_MV              150
#define ECG_SAT_BLANK_MS               100
/* Tras reconectar un electrodo no se juzga la calidad durante este tiempo (el AD8232 vuelve al centro). */
#define ECG_Q_LEAD_GRACE_MS            3000
#define ECG_Q_HOLD_MS                  2000   /* = ECG_R_LEARN_SAMPLES en ms */
BUILD_ASSERT(ECG_Q_HOLD_MS * ECG_SAMPLE_RATE_HZ / 1000 >= ECG_R_LEARN_SAMPLES, "ECG_Q_HOLD_MS debe cubrir el aprendizaje del detector");
BUILD_ASSERT(ECG_Q_CLEAR_S < ECG_Q_NOISE_WINDOW_S, "ECG_Q_CLEAR_S debe ser menor que la ventana");

/* Método de Angyal et al. para PAM/PAS/PAD online: umbrales FIJOS del método oscilométrico (fracción de la
 * amplitud máxima). Son los valores POR DEFECTO; se ajustan sin recompilar desde el Modo Técnico del Nodo
 * (TECH_SBP_RATIO_PCT y TECH_DBP_RATIO_PCT, en %; nvs_thresholds.c los guarda en flash). El sesgo real solo se
 * mide contra un tensiómetro de referencia (PRS-3: error medio <= +-5 mmHg, desviación estándar <= 8 mmHg). */
#ifndef NIBP_SBP_RATIO
#define NIBP_SBP_RATIO   0.70f   /* 70% de la amplitud máxima, rama ascendente */
#endif
#ifndef NIBP_DBP_RATIO
#define NIBP_DBP_RATIO   0.65f   /* 65% de la amplitud máxima, rama descendente */
#endif

#endif /* APP_CONFIG_H_ */
