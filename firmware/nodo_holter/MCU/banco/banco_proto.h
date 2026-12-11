#ifndef BANCO_PROTO_H_
#define BANCO_PROTO_H_

/* ============================================================================
 *  banco_proto.h — Contrato BLE del firmware de BANCO (pruebas de hardware por etapas).
 *
 *  C puro (sin Zephyr): lo incluyen el firmware (MCU/banco) y las pruebas en el PC (tests/). El espejo
 *  del navegador es Nodo/data_banco/banco_proto.js; el Nodo (src/banco) solo conoce los UUID, los
 *  canales y las órdenes PARO / KEEPALIVE. Cualquier cambio aquí se repite en banco_proto.js y se
 *  verifica con el vector común (tests/test_banco_proto.c <-> Nodo/test/test_banco_proto.js).
 *
 *  El banco NO es monitoreo: no hay sesión, alarmas, planificador ni Apagado Seguro. Cada etapa se
 *  enciende y se prueba por separado desde el dashboard del Nodo. Una falla detectada es un INDICADOR
 *  (bit en el bloque de estado), nunca una protección: toda orden se ejecuta.
 *
 *  Todo es Little-Endian.
 * ============================================================================ */

#include <stdint.h>

/* ---- Servicio GATT: base 9c9b00xx-330c-4a4b-93b1-6a1a2e6f0a01 (la de producción es 9c9a00xx) ------
 * Un Nodo de producción no reconoce este servicio y el del banco no reconoce el de producción. */
#define BANCO_UUID_W0(x)     (0x9c9b0000UL | (x))
#define BANCO_UUID_W1        0x330c
#define BANCO_UUID_W2        0x4a4b
#define BANCO_UUID_W3        0x93b1
#define BANCO_UUID_W4        0x6a1a2e6f0a01ULL

#define BANCO_UUID_SVC       0x01
#define BANCO_UUID_CMD       0x02   /* write (con y sin respuesta): una orden */
#define BANCO_UUID_RESP      0x03   /* notify: resultado de cada orden */
#define BANCO_UUID_STATUS    0x04   /* notify: estado de todas las etapas (periódico y en cada cambio) */
#define BANCO_UUID_STREAM    0x05   /* notify: señales muestreadas (ECG, presión) */
#define BANCO_UUID_LOG       0x06   /* notify: líneas de LOG_* del Holter */

#define BANCO_DEVICE_NAME    "Holter-BANCO"
#define BANCO_PROTO_VERSION  2   /* 2: interfaz, señales analógicas, I2C (OLED, RTC, batería, IMU) y microSD */

/* ATT_MTU mínimo con que el Holter notifica (el Nodo lo exige antes de suscribirse). Ningún mensaje del
 * banco pasa de BANCO_NOTIFY_MAX bytes. */
#define BANCO_MIN_ATT_MTU    200
#define BANCO_NOTIFY_MAX     (BANCO_MIN_ATT_MTU - 3)

/* ---- Canales del WebSocket del Nodo ------------------------------------------------------------------
 * Nodo -> navegador, mensaje binario: [canal u8][payload tal como llegó por BLE].
 * Navegador -> Nodo, mensaje binario: payload de una orden (va a CMD tal cual).
 * Navegador -> Nodo, texto "k": keepalive (el Nodo lo reenvía como BANCO_OP_KEEPALIVE).
 * Nodo -> navegador, texto: JSON del propio Nodo (enlace, RSSI, MTU, caídas). */
#define BANCO_CH_RESP        1
#define BANCO_CH_STATUS      2
#define BANCO_CH_STREAM      3
#define BANCO_CH_LOG         4

/* ---- Órdenes (característica CMD): [seq u8][op u8][argumentos] ---------------------------------------
 * seq lo elige quien envía (1..255; 0 = sin respuesta esperada) y vuelve en la respuesta. */
#define BANCO_CMD_MAX        64
#define BANCO_CMD_HDR        2

#define BANCO_OP_PARO            0x00  /* -                     apaga y vacía (bomba 0, válvula abierta, riel OFF tras el
                                        *                       vaciado) y silencia el buzzer. Siempre se ejecuta. */
#define BANCO_OP_KEEPALIVE       0x01  /* -                     sin respuesta: el dashboard sigue vivo */
#define BANCO_OP_STATUS          0x02  /* -                     publica el estado ya (además de la respuesta) */
#define BANCO_OP_SYS_INFO        0x03  /* -                     -> [proto u8][fw_major u8][fw_minor u8][fw_patch u8]
                                        *                          [reset_cause u32][uptime_ms u32][n_params u16][build...\0] */
#define BANCO_OP_PARAM_INFO      0x04  /* [idx u16]             -> [idx u16][id u16][tipo u8][grupo u8][def f32][min f32][max f32]
                                        *                          [nombre\0][unidad\0][opciones\0]  (idx = posición en la tabla) */
#define BANCO_OP_PARAM_GET       0x05  /* [id u16]              -> [id u16][valor f32] */
#define BANCO_OP_PARAM_SET       0x06  /* [id u16][valor f32]   -> [id u16][valor f32 aplicado] */
#define BANCO_OP_PARAM_DEFAULTS  0x07  /* -                     todos los parámetros a su valor por defecto (producción) */

#define BANCO_OP_VCC             0x10  /* [on u8]               VCC conmutado P0.13 (OLED, DS3231, ADS1115, microSD) */
#define BANCO_OP_BATT_DIV        0x11  /* [on u8]               P1.00: divisor de batería (y VDD del ADS1115 si la placa lo conmuta) */
#define BANCO_OP_RAIL            0x12  /* [on u8]               riel de actuadores P0.09 (boost 6 V, buck 3 V, sensor de presión) */

#define BANCO_OP_PUMP            0x20  /* [duty_x10 u16]        bomba, 0..1000 = 0..100,0 % (con o sin riel) */
#define BANCO_OP_VALVE           0x21  /* [modo u8][x10 u16]    válvula: modo 0 = % SELLADO (según la lógica NA/NC),
                                        *                       modo 1 = duty crudo del PWM; 0..1000 */
#define BANCO_OP_ACT_ZERO        0x22  /* -                     bomba 0 y válvula ABIERTA (según la lógica); no toca el riel */
#define BANCO_OP_VENT            0x23  /* -                     secuencia "apagar y vaciar" (la misma de PARO, sin cancelar pruebas) */

/* ---- Interfaz ---------------------------------------------------------------------------------------- */
#define BANCO_OP_LED_ROJO        0x30  /* [on u8]               LED rojo de la interfaz (P1.06) */
#define BANCO_OP_BUZZER          0x31  /* [hz u16][ms u16]      buzzer pasivo (P1.04, PWM1, 50 %): hz = 0 lo silencia;
                                        *                       ms = 0 suena hasta la próxima orden */

/* ---- Señales analógicas: ECG (AD8232) y presión (sensor DC y ruta AC) por el SAADC -------------------------
 * Muestreo propio del banco (14 bit, sobremuestreo x16, ref. interna, 0..3,6 V) a fs Hz de los canales de `mask`.
 * Las muestras salen por STREAM (formato abajo). El lead-off (LO+ P1.13, LO- P1.15) se lee siempre. */
#define BANCO_OP_SEN_START       0x40  /* [fs_hz u16][mask u8]  -> [fs_hz u16][mask u8][n_por_mensaje u8] */
#define BANCO_OP_SEN_STOP        0x41  /* -                     */
#define BANCO_OP_PRS_CERO        0x42  /* -                     el cero de presión pasa a ser la media DC actual
                                        *                       -> [cero_mv f32]  (requiere el canal DC corriendo) */
#define BANCO_SEN_ECG            0x01  /* AIN7, P0.31: salida del AD8232 */
#define BANCO_SEN_PDC            0x02  /* AIN0, P0.02: presión DC (sensor, por R41) */
#define BANCO_SEN_PAC            0x04  /* AIN5, P0.29: presión AC (pasa-banda, U11C) */
#define BANCO_SEN_HW_MASK        0x07  /* canales que pasan por el SAADC */
/* Canales CALCULADOS por el análisis de ECG (banco_ecg.c, cadena y detector de producción). Exigen BANCO_SEN_ECG y
 * fs = ECG_SAMPLE_RATE_HZ (250): los filtros están diseñados para esa frecuencia. */
#define BANCO_SEN_ECGF           0x08  /* ECG filtrado, rama de telemetría (0,5-40 Hz), código + 8192 (centro) */
#define BANCO_SEN_ECGR           0x10  /* marca de onda R: 0 = nada; k > 0 = el cruce del umbral fue k-1 muestras antes */
#define BANCO_SEN_MASK_ALL       0x1F
#define BANCO_SEN_ECG_FS         250
#define BANCO_SEN_FS_MIN         50
#define BANCO_SEN_FS_MAX         500
#define BANCO_SEN_FULL_MV        3600  /* fondo de escala del SAADC (0,6 V / (1/6)) */
#define BANCO_SEN_CODES          16384 /* 14 bit */

/* ---- Bus I2C (con VCC encendido): escaneo, batería (ADS1015/ADS1115), RTC DS3231, IMU LSM6DS3, OLED -------- */
#define BANCO_OP_I2C_SCAN        0x50  /* -                     -> [n u8][dirección u8 x n] (0x08..0x77) */
#define BANCO_OP_BATT_READ       0x51  /* -                     -> [crudo i16][config u16][v_pin f32][v_pack f32]
                                        *                       AIN0 vs GND, PGA ±4,096 V, single-shot. v_pack = v_pin x
                                        *                       la relación del divisor (parámetro). Requiere P1.00 */
#define BANCO_OP_RTC_READ        0x52  /* -                     -> fecha y hora (BANCO_RTC_LEN, abajo) */
#define BANCO_OP_RTC_SET         0x53  /* [anio u16][mes][dia][hora][min][seg][dia_sem 1..7]
                                        *                       escribe, borra OSF y relee -> igual que RTC_READ */
#define BANCO_OP_IMU_READ        0x54  /* -                     -> [dir u8][who_am_i u8][ax ay az gx gy gz temp i16]
                                        *                       (crudo; ±2 g y ±250 dps: 0,061 mg y 8,75 mdps por LSB) */
#define BANCO_OP_OLED            0x55  /* [modo u8][texto...]   0 apagar, 1 pantalla de prueba, 2 todos los píxeles,
                                        *                       3 texto (hasta 60 B, '|' = salto de línea) */
#define BANCO_OP_I2C_RECOVER     0x56  /* -                     recuperación del bus (9 pulsos de SCL + STOP) */
#define BANCO_OP_I2C_LINEAS      0x57  /* [modo u8]             muestrea SDA y SCL como GPIO ~200 ms
                                        *                       -> BANCO_LINEAS (abajo). Modos: 0 medir sin tocar el
                                        *                       periférico, 1 soltar los pines (TWIM suspendido, pines
                                        *                       como entrada sin pull) y medir, 2 reconectar el TWIM */
#define BANCO_LIN_MEDIR          0
#define BANCO_LIN_SOLTAR         1
#define BANCO_LIN_RECONECTAR     2
/* [modo u8][conectado u8][sda_alto u16 ‰][scl_alto u16 ‰][sda_cambios u16][scl_cambios u16][muestras u32][ms u16]
 * alto = fracción de muestras leídas en 1 lógico (umbral ~0,7 VDD); cambios = flancos vistos (saturan en 65535). */
#define BANCO_LINEAS_LEN         (1 + 1 + 2 + 2 + 2 + 2 + 4 + 2)
#define BANCO_OLED_OFF           0
#define BANCO_OLED_PRUEBA        1
#define BANCO_OLED_LLENO         2
#define BANCO_OLED_TEXTO         3

/* RTC_READ / RTC_SET: [seg u8][min u8][hora u8][dia_sem u8][dia u8][mes u8][anio u16][osf u8][temp_x100 i16]
 *                     [control u8][status u8]  (tal como los entrega el DS3231, ya en binario) */
#define BANCO_RTC_LEN            (6 + 2 + 1 + 2 + 1 + 1)

/* Direcciones conocidas (bits de `encontrados` en el bloque I2C). */
#define BANCO_I2C_OLED           0x01  /* 0x3C */
#define BANCO_I2C_ADS            0x02  /* 0x48 */
#define BANCO_I2C_RTC            0x04  /* 0x68 */
#define BANCO_I2C_IMU            0x08  /* 0x6A o 0x6B */

/* ---- microSD (con VCC encendido). Corren en un hilo propio: la respuesta llega al terminar -----------------
 * Cada orden enciende el SPI, inicializa, monta, hace lo suyo, desmonta y deja el SPI suspendido: entre órdenes
 * no queda nada montado (cortar VCC entre pruebas es seguro). Si falla, rc = IO, errno = el de la etapa y los
 * datos empiezan con la etapa (BANCO_SD_ET_*). */
#define BANCO_OP_SD_INFO         0x60  /* -                     -> [etapa u8][sectores u32][bytes_sector u32]
                                        *                          [total_mb u32][libre_mb u32] */
#define BANCO_OP_SD_TEST         0x61  /* [kb u16]              escribe BANCO.TST (kb KiB), relee y compara
                                        *                       -> [etapa u8][kb u16][ms_escritura u32][ms_lectura u32]
                                        *                          [bytes_distintos u32][libre_mb u32] */
#define BANCO_OP_SD_BIN          0x62  /* [segundos u16]        graba BANCOnn.BIN con el formato real (sd_format.h):
                                        *                       encabezado, ECG a 250 Hz, presión a 50 Hz si están
                                        *                       los dos canales, y cierre. Usa las señales del SAADC
                                        *                       (arranca la adquisición a 250 Hz si estaba detenida)
                                        *                       -> [etapa u8][tramas u32][bytes u32][ms u32][nombre\0] */
#define BANCO_OP_SD_LIST         0x63  /* -                     -> [etapa u8][n u8][(bytes u32, nombre\0) x n]
                                        *                       (lo que quepa en el mensaje) */
#define BANCO_OP_SD_BORRAR       0x64  /* [nombre\0]            borra un archivo de prueba (solo BANCO*) */
#define BANCO_SD_ET_NINGUNA      0
#define BANCO_SD_ET_INIT         1     /* disk_access_init: la tarjeta no responde por SPI */
#define BANCO_SD_ET_MONTAJE      2     /* fs_mount: sin FAT legible */
#define BANCO_SD_ET_ABRIR        3
#define BANCO_SD_ET_ESCRIBIR     4
#define BANCO_SD_ET_LEER         5
#define BANCO_SD_ET_COMPARAR     6     /* lo leído no coincide con lo escrito */
#define BANCO_SD_ET_ADC          7     /* SD_BIN: la adquisición no entrega muestras */
#define BANCO_SD_ET_VCC          8     /* VCC apagado */
#define BANCO_SD_KB_MAX          4096

/* ---- Respuesta (característica RESP): [seq u8][op u8][rc i8][errno i16][datos] ------------------------- */
#define BANCO_RESP_HDR       5

#define BANCO_RC_OK           0
#define BANCO_RC_ARG         -1   /* argumentos con longitud o valor inválidos */
#define BANCO_RC_OP          -2   /* orden desconocida o no implementada en esta versión */
#define BANCO_RC_HW          -3   /* el periférico o el driver no está disponible (errno dice cuál error) */
#define BANCO_RC_BUSY        -4   /* hay otra operación del mismo recurso en curso */
#define BANCO_RC_TIMEOUT     -5
#define BANCO_RC_IO          -6   /* el periférico respondió con error (errno dice cuál) */
#define BANCO_RC_NODO        -7   /* la genera el NODO: la orden no llegó al Holter (sin enlace o escritura rechazada) */

/* ---- Estado (característica STATUS): [ver u8][t_ms u32][bloques...] -----------------------------------
 * Cada bloque: [etapa u8][len u8][estado u8][ind u16][datos (len - 3 B)]. len cuenta desde `estado`.
 * Un navegador que no conoce una etapa la muestra igual con su estado e indicadores (en hexadecimal). */
#define BANCO_STATUS_HDR     5
#define BANCO_BLK_HDR        5   /* etapa + len + estado + ind */
#define BANCO_STATUS_MAX     200

/* Estado genérico de una etapa. */
#define BANCO_EST_APAGADA      0
#define BANCO_EST_ENCENDIDA    1
#define BANCO_EST_EN_CURSO     2
#define BANCO_EST_OK           3
#define BANCO_EST_FALLA        4
#define BANCO_EST_SIN_RESPUESTA 5

/* Etapas. */
#define BANCO_ETAPA_SYS      0x01
#define BANCO_ETAPA_ALIM     0x02
#define BANCO_ETAPA_ACT      0x03
#define BANCO_ETAPA_IO       0x04
#define BANCO_ETAPA_UI       0x05
#define BANCO_ETAPA_SEN      0x06
#define BANCO_ETAPA_I2C      0x07
#define BANCO_ETAPA_SD       0x08
#define BANCO_ETAPA_ECG      0x09

/* SYS: datos = [uptime_s u32][reset_cause u32][politica u8][ka_edad_ms u16][perdidas u16]
 *              [ult_tipo u8][ult_t_s u32][ult_accion u8][conectado u8][log_perdidas u16]
 *   ka_edad_ms: ms desde el último keepalive (0xFFFF = ninguno en esta conexión o > 65 s).
 *   ult_tipo: BANCO_PERDIDA_*; ult_accion: BANCO_POLITICA_* que se aplicó. */
#define BANCO_SYS_LEN        (4 + 4 + 1 + 2 + 2 + 1 + 4 + 1 + 1 + 2)
#define BANCO_IND_SYS_SIN_KEEPALIVE   0x0001   /* hay actuadores activos y venció el plazo del keepalive */
#define BANCO_IND_SYS_LOG_PERDIDO     0x0002   /* se descartaron líneas de log (enlace lento) */

#define BANCO_PERDIDA_NINGUNA   0
#define BANCO_PERDIDA_BLE       1   /* se cayó el enlace BLE con el Nodo */
#define BANCO_PERDIDA_KEEPALIVE 2   /* el BLE sigue, pero el dashboard dejó de mandar keepalive */

#define BANCO_POLITICA_MANTENER     0
#define BANCO_POLITICA_PARAR_BOMBA  1
#define BANCO_POLITICA_APAGAR       2   /* apagar y vaciar */
#define BANCO_ACCION_NINGUNA        0xFF /* ult_accion: no había actuadores activos, no se hizo nada */

/* ALIM: datos = [vcc u8][div u8][riel u8][vcc_s u32][riel_s u32]   (segundos encendido; 0 si apagado)
 *   estado = ENCENDIDA si algún dominio está encendido. */
#define BANCO_ALIM_LEN       (1 + 1 + 1 + 4 + 4)
#define BANCO_IND_ALIM_I2C_ERR    0x0001   /* no se pudo suspender o reanudar el bus I2C */
#define BANCO_IND_ALIM_SPI_ERR    0x0002   /* no se pudo suspender o reanudar el SPI de la microSD */

/* ACT: datos = [bomba_x10 u16][sello_x10 u16][duty_valv_x10 u16][logica u8][pol_bomba u8][pol_valv u8]
 *              [hz_bomba f32][hz_valv f32][vaciado_ms u32]
 *   sello_x10: % SELLADO de la válvula según la lógica; duty_valv_x10: duty eléctrico real del PWM.
 *   vaciado_ms: ms que faltan de un vaciado en curso (0 = ninguno). */
#define BANCO_ACT_LEN        (2 + 2 + 2 + 1 + 1 + 1 + 4 + 4 + 4)
#define BANCO_IND_ACT_SIN_RIEL    0x0001   /* duty > 0 con el riel apagado (permitido: solo se informa) */
#define BANCO_IND_ACT_PWM_ERR     0x0002   /* el driver PWM rechazó el último valor (ver log) */
#define BANCO_IND_ACT_VACIANDO    0x0004

/* IO: datos = [sw1 u8][sw2 u8][pulsos_sw1 u16][pulsos_sw2 u16] */
#define BANCO_IO_LEN         (1 + 1 + 2 + 2)

/* UI: datos = [led u8][buzzer_hz u16][buzzer_ms u16]   (buzzer_ms: lo que falta; 0xFFFF = continuo) */
#define BANCO_UI_LEN         (1 + 2 + 2)
#define BANCO_IND_UI_PWM_ERR      0x0001   /* el PWM del buzzer rechazó el valor */

/* SEN: datos = [corriendo u8][fs u16][mask u8][lo_mas u8][lo_menos u8][perdidos u16]
 *              [ecg_mv u16][pdc_mv u16][pac_mv u16][mmhg_x10 i16]
 *   *_mv: media del último medio segundo (0 si el canal no corre). mmhg_x10 = (pdc_mv - cero) / pendiente, x10.
 *   lo_mas / lo_menos: 1 = electrodo suelto (salidas LO+ / LO- del AD8232). perdidos: mensajes de STREAM
 *   que no se pudieron enviar (enlace lento). */
#define BANCO_SEN_LEN        (1 + 2 + 1 + 1 + 1 + 2 + 2 + 2 + 2 + 2)
#define BANCO_IND_SEN_SAT         0x0001   /* algún canal en el tope del ADC en el último medio segundo */
#define BANCO_IND_SEN_ADC_ERR     0x0002   /* el SAADC no terminó una conversión a tiempo */
#define BANCO_IND_SEN_LEADOFF     0x0004   /* algún electrodo suelto */

/* I2C: datos = [bus u8][encontrados u8][oled u8][imu_dir u8]
 *   bus: 1 = activo (VCC encendido y bus reanudado). encontrados: BANCO_I2C_* del último escaneo.
 *   oled: 1 = encendido. imu_dir: dirección del IMU encontrada (0 = ninguna). */
#define BANCO_I2C_LEN        (1 + 1 + 1 + 1)
#define BANCO_IND_I2C_ERR         0x0001   /* la última operación del bus falló (ver log) */
#define BANCO_IND_I2C_OSF         0x0002   /* el DS3231 tiene OSF: su hora no es confiable */

/* SD: datos = [ocupada u8][ult_op u8][ult_etapa u8][ult_errno i16][ult_ms u32]
 *   estado: EN_CURSO mientras corre una orden; OK o FALLA según la última; APAGADA si no hubo ninguna. */
#define BANCO_SD_LEN         (1 + 1 + 1 + 2 + 4)

/* ECG: datos = [activo u8][fc_lpm u16][latidos u32][rr_ms u16][rechazos u16][snr_x10 u16][amp_uv u32][flags u8]
 *   activo: 1 = el análisis corre (señales a 250 Hz con el canal ECG). fc_lpm: FC vigente (0 = todavía no o sin
 *   latidos en 6 s). latidos: ondas R detectadas desde el arranque. rr_ms: último R-R. rechazos: R-R descartados
 *   (anómalos frente a la mediana o fuera de 20..300 lpm). snr_x10: pico medio de derivada de los QRS / derivada
 *   media entre latidos (producción exige >= 6). amp_uv: pico a pico del ECG filtrado (0,5-40 Hz) en el pin del
 *   ADC durante los últimos 2 s. flags: BANCO_ECG_F_*.
 *   estado: EN_CURSO aprendiendo o sin FC todavía; OK con FC; FALLA con electrodo suelto, saturación o ruido. */
#define BANCO_ECG_LEN        (1 + 2 + 4 + 2 + 2 + 2 + 4 + 1)
#define BANCO_ECG_F_LEADOFF       0x01
#define BANCO_ECG_F_SAT           0x02   /* saturación sostenida (ECG_SAT_BLANK_MS) */
#define BANCO_ECG_F_APRENDE       0x04   /* los primeros 2 s tras un (re)inicio: sin detecciones */
#define BANCO_ECG_F_RUIDO         0x08   /* snr < ECG_Q_SNR_MIN */
#define BANCO_ECG_F_SALTO         0x10   /* hubo un salto brusco y se reinició (desde el último estado) */
#define BANCO_IND_ECG_LEADOFF     0x0001
#define BANCO_IND_ECG_SAT         0x0002
#define BANCO_IND_ECG_RUIDO       0x0004

/* ---- Señales (característica STREAM): [tipo u8][seq u16][t_ms u32][fs u16][mask u8][n u8][datos] ----------
 * tipo 1: n muestras por canal, intercaladas por muestra en el orden de los bits de mask (ECG, PDC, PAC), cada una
 * u16 = código del SAADC (0..16383 = 0..3600 mV). t_ms = hora (k_uptime) de la primera muestra. seq crece de a 1
 * por mensaje: un salto indica mensajes perdidos. */
#define BANCO_STREAM_HDR     11
#define BANCO_STREAM_SEN     1

/* ---- Log (característica LOG): [nivel u8][t_ms u32][texto UTF-8, sin \0] ------------------------------ */
#define BANCO_LOG_HDR        5
#define BANCO_LOG_TXT_MAX    160
#define BANCO_LOG_ERR        1
#define BANCO_LOG_WRN        2
#define BANCO_LOG_INF        3
#define BANCO_LOG_DBG        4

/* ---- Parámetros ---------------------------------------------------------------------------------------- */
#define BANCO_PTYPE_FLOAT    0
#define BANCO_PTYPE_INT      1
#define BANCO_PTYPE_ENUM     2   /* entero de min a max; `opciones` = textos separados por '|' */

#define BANCO_GRUPO_SYS      1
#define BANCO_GRUPO_ACT      2
#define BANCO_GRUPO_SEN      3   /* sensores: presión y batería */

#endif /* BANCO_PROTO_H_ */
