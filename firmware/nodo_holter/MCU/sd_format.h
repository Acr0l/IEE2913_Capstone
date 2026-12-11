#ifndef SD_FORMAT_H_
#define SD_FORMAT_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ============================================================================
 *  sd_format.h — Formato binario del archivo de sesión en la microSD (versión 4, SDF_FORMAT_VERSION).
 *
 *  C puro, sin Zephyr: lo usa storage_sd.c y se puede compilar y probar en el PC. python/read_holter.py
 *  lee este mismo formato (validar CRC, índices y huecos); si cambia algo aquí, cambia allá.
 *
 *  Un archivo por sesión: /SD:/YYMMDDnn.BIN (nombre 8.3, nn = 01..99). Todo little-endian. El archivo
 *  es una secuencia de tramas de EXACTAMENTE 512 B (un sector), alineadas al sector. Una trama
 *  corrupta se descarta sola (CRC); el resto del archivo sigue siendo legible.
 *
 *  Trama común:
 *    off  bytes  campo
 *      0    1    0xA5 (sincronía)
 *      1    1    tipo (nibble alto) | banderas (nibble bajo, SD_FLAG_* de telemetry.h:
 *                1 = estabilizando, 2 = hora inválida, 4 = hueco previo, 8 = electrodo suelto)
 *      2    4    t_unix: hora local del RTC, en s (epoch "ingenuo": la hora local como si fuera UTC)
 *      6    4    idx (ver cada tipo)
 *     10  500    payload
 *    510    2    CRC-16/CCITT-FALSE de los bytes 0 a 509
 *
 *  Tipos:
 *    1 Encabezado (primera trama del archivo, con sync inmediato), idx = 0. Payload en sdf_header_info
 *      (offsets en sd_format.c; la versión 3 agrega la calibración de presión y file_seq).
 *    2 ECG: idx = índice de la 1ª muestra. 250 x u16 = exactamente 1.000 s a 250 Hz. 0xFFFF = sin dato
 *      (hueco o relleno). La trama k cubre las muestras [250k, 250k+250). Si faltan tramas enteras el salto
 *      de idx lo muestra. Cada muestra (versión 4):
 *        bits 13..0  código ADC CRUDO (0..16383), el MISMO que analizó el firmware (acotado a 0..16383)
 *        bit 14      el detector de onda R del firmware informó un latido EN ESTA muestra (al cerrar su
 *                    ventana de pico: ~80 ms después del cruce de umbral; ver ecg_analysis.c)
 *        bit 15      electrodo suelto en esta muestra, tal como lo vio el análisis (leads_off_now)
 *      Los bits 14 y 15 nunca van juntos (con el electrodo suelto no se detectan latidos), así que 0xFFFF
 *      no se confunde con una muestra. Con ellos el Nodo replica EXACTAMENTE el detector (holter_db.js).
 *      Versión 3 y anteriores: solo el código (bits 14-15 en 0).
 *    3 Presión (solo con NIBP activo): idx = índice de la 1ª muestra EN UNIDADES DE 250 Hz (la misma base
 *      que el idx del ECG). Las muestras son de 50 Hz, así que dentro de una trama el índice de la
 *      muestra k es idx + 5k; un salto distinto de 5 entre muestras es una muestra perdida. n u16, luego
 *      hasta 124 x (DC u16, AC u16) = 2.48 s. El firmware arma tramas de 12 grupos de 10 pares (120 pares,
 *      2.4 s); la última trama de un ciclo (o la que precede a un salto de índice) es PARCIAL y lleva su n.
 *      Bandera 4 (hueco previo): faltan muestras justo antes de esta trama DENTRO del mismo ciclo; el
 *      comienzo de un ciclo nuevo no la lleva.
 *    4 Eventos: idx = contador acumulado de eventos de la sesión (el del primero de la trama). n u8 y
 *      hasta 41 registros de 12 B: t u32, tipo u8 (SDF_EVT_*), código u8, 3 x i16 (v[0..2]). El catálogo
 *      de tipos, códigos y significado de v[] está más abajo. Los críticos (alarma, ACK, resultado NIBP,
 *      falla, aborto) se escriben y sincronizan en cuanto ocurren; el resto se agrupa hasta 5 s.
 *    5 Cierre: idx = 0. Hora de fin, motivo, totales y contadores de pérdidas y de ciclos de presión
 *      (sdf_close_info). Puede faltar tras un reset o un corte: el lector debe tolerar un archivo sin cierre.
 *    6 IMU (RESERVADO): idx = índice; 12 B por muestra. No se escribe mientras no haya IMU.
 *
 *  El idx lo asigna el productor del dato, no el archivo: si se descarta un bloque, el salto de idx
 *  mide exactamente cuántas muestras faltan.
 * ============================================================================ */

#define SDF_FRAME_SIZE       512
#define SDF_SYNC             0xA5
#define SDF_HEADER_LEN       10
#define SDF_PAYLOAD_LEN      500
#define SDF_CRC_OFF          510

#define SDF_TYPE_HEADER      1
#define SDF_TYPE_ECG         2
#define SDF_TYPE_PRESSURE    3
#define SDF_TYPE_EVENTS      4
#define SDF_TYPE_CLOSE       5
#define SDF_TYPE_IMU         6

#define SDF_FORMAT_VERSION   4
#define SDF_ECG_CODE_MASK    0x3FFFU   /* bits del código ADC en una muestra de ECG */
#define SDF_ECG_RMARK        0x4000U   /* latido detectado por el firmware en esta muestra (v4) */
#define SDF_ECG_LEADOFF      0x8000U   /* electrodo suelto en esta muestra (v4) */
#define SDF_ECG_PER_FRAME    250
#define SDF_NO_DATA          0xFFFF
#define SDF_PRS_PER_FRAME    124
#define SDF_EVENTS_PER_FRAME 41
#define SDF_EVENT_LEN        12

/* ---------------------------------------------------------------------------------------------
 *  Catálogo de eventos (tipo 4). Registro: t u32 | kind u8 | code u8 | v[3] i16.
 *  "x10", "x100": el valor físico multiplicado por 10 o 100 y redondeado (sdf_scale_i16). SDF_NAN_I16 =
 *  magnitud no medida o no disponible. Los marcados [C] son críticos (se sincronizan al instante).
 * --------------------------------------------------------------------------------------------- */
#define SDF_EVT_ALARM           1   /* [C] alarma levantada. code = código de alarma (0x01..0x17) */
#define SDF_EVT_ACK             2   /* [C] ACK del Nodo. code = código de alarma */
#define SDF_EVT_NIBP            3   /* [C] resultado NIBP válido. v = PAM, PAS, PAD en mmHg x10 */
/* 4: sin asignar. */
#define SDF_EVT_RESET           5   /* reinicio dentro de la sesión. code = SDF_RESET_* */
#define SDF_EVT_NIBP_INVALID    6   /* lectura inválida por calidad. code = nibp_est_status_t (0 no se usa);
                                     * v = entradas de la envolvente, muestras perdidas del ciclo, primer latido alto (0/1) */
#define SDF_EVT_ABORT           7   /* [C] ciclo abortado. code = motivo (SDF_ABORT_*);
                                     * v = fase (SDF_PHASE_*), presión de manga x10 (última conocida), s desde el inicio x10 */
#define SDF_EVT_FAULT           8   /* [C] falla del sistema de actuación, informada AL TERMINAR el ciclo: la presión no
                                     * subió. code = nibp_fault_t; el firmware solo emite 5 (NIBP_FAULT_PUMP_NO_ADVANCE):
                                     * v = presión máxima alcanzada x100, mínimo esperado x100, objetivo de inflado x10.
                                     * (Los demás códigos son de registros de firmwares anteriores, con detectores.) */
#define SDF_EVT_SENSOR          9   /* cero del sensor. El firmware solo emite code 0, en cada auto-cero:
                                     * v = cero medido en mmHg respecto del cero de la recta x100, cero medido en mV x10, 0.
                                     * (1..4, NIBP_FAULT_SENSOR_*, son de registros de firmwares anteriores.) */
#define SDF_EVT_METRICS         10  /* métricas del ciclo, 2 registros. code 0: tasa de inflado mmHg/s x100, fuga mmHg/s x100,
                                     * tiempo de vaciado s x10. code 1: tasa de desinflado mmHg/s x100, cero mmHg x100,
                                     * tensión mínima del pack V x100 (la medida antes de inflar). */
#define SDF_EVT_CYCLE_START     11  /* inicio de ciclo. code = SDF_RUN_*; v = objetivo de inflado mmHg x10, pack V x100, 0 */
#define SDF_EVT_CYCLE_END       12  /* fin de ciclo. code = SDF_OUT_*; v = duración total s x10, tasa media de desinflado
                                     * mmHg/s x100, objetivo de inflado mmHg x10 */
#define SDF_EVT_CYCLE_SKIPPED   13  /* ciclo omitido. code = SDF_SKIP_*; v = pack V x100 (o SDF_NAN_I16), estado del sistema,
                                     * código de error (rc) de la lectura de batería o del SAADC; 0 en las demás causas */
#define SDF_EVT_BATTERY         14  /* lectura de batería. code = origen (SDF_BATT_*); v = pack V x100, %, 0 */
#define SDF_EVT_STATE           15  /* cambio de estado del sistema. code = estado nuevo; v = estado anterior, 0, 0 */
#define SDF_EVT_SD              16  /* [C] suceso de la SD. code = SDF_SD_*; v[0] = detalle */
#define SDF_EVT_SESSION         17  /* suceso de la sesión. code = SDF_SESSION_* */
#define SDF_EVT_TEST            18  /* SOLO el build de prueba (CONFIG_HOLTER_TEST, test_instr.c). code = SDF_TEST_*:
                                     *   0 SD:     v = latencia de escritura máx (0,1 ms), media (0,1 ms), tramas medidas,
                                     *             en la ventana de 10 s que termina en t. Latencia = fs_write terminado -
                                     *             encolado del ítem que completó la trama (PROTOCOLO_VALIDACION.md §4)
                                     *   1 RAM:    v = RAM ocupada pico (unidades de 16 B), heap máximo asignado (B),
                                     *             menor pila libre entre todos los hilos (B)
                                     *   2 MARCA:  v = periodo de presión del build de prueba (s), versión de la
                                     *             instrumentación, RAM estática (16 B). En cada tick de 10 s (redundante).
                                     * Los valores saturan en 32767. Un archivo de producción no lleva ninguno. */

/* SDF_EVT_TEST, code */
#define SDF_TEST_SD             0
#define SDF_TEST_RAM            1
#define SDF_TEST_MARKER         2

#define SDF_NAN_I16             (-32768)

/* SDF_EVT_RESET */
#define SDF_RESET_SD_ERROR      1   /* el archivo se reabrió tras un error de la SD */

/* SDF_EVT_SD */
#define SDF_SD_ERROR            1   /* la SD pasó a ERROR (tarjeta ausente, llena o escritura fallida) */
#define SDF_SD_REOPENED         2   /* reabierta tras un error de escritura. v[0] = intentos */
#define SDF_SD_RECOVERED        3   /* reabierta desde ERROR (archivo nuevo) */
#define SDF_SD_LOW_SPACE        4   /* poco espacio libre al abrir. v[0] = MB libres */

/* SDF_EVT_SESSION */
#define SDF_SESSION_PREV_INTERRUPTED 1   /* la sesión anterior terminó por un reinicio (bit5 de Slow_Telemetry[19]);
                                          * v[0] = RESET_KIND_* y v[1] = detalle (reset_diag.h; 0/0 en firmwares
                                          * anteriores a la v2.2) */

/* SDF_EVT_BATTERY, origen */
#define SDF_BATT_PERIODIC       0
#define SDF_BATT_ON_DEMAND      1   /* antes de un ciclo de presión o al iniciar la sesión */

/* SDF_EVT_CYCLE_START, code */
#define SDF_RUN_START           1   /* medición de arranque */
#define SDF_RUN_SLOT            2   /* slot del calendario */
#define SDF_RUN_RETRY           3   /* reintento tras una lectura inválida */

/* SDF_EVT_CYCLE_END, code */
#define SDF_OUT_SKIPPED         0   /* no partió (guarda o SAADC) */
#define SDF_OUT_ABORTED         1   /* terminó por falla, parada o apagado */
#define SDF_OUT_INVALID         2   /* terminó con estimación inválida */
#define SDF_OUT_VALID           3

/* SDF_EVT_CYCLE_SKIPPED, code */
#define SDF_SKIP_STATE          1   /* el estado no era adquisición ECG */
#define SDF_SKIP_BATT_READ      2   /* la lectura de batería bajo demanda falló */
#define SDF_SKIP_BATT_STALE     3   /* sin lectura de batería reciente */
#define SDF_SKIP_BATT_LOW       4   /* pack bajo el mínimo del ciclo */
#define SDF_SKIP_STATE_CHANGED  5   /* el estado cambió durante la lectura de batería */
#define SDF_SKIP_SAADC          6   /* el SAADC no pasó a ECG+NIBP */

/* SDF_EVT_ABORT, code */
#define SDF_ABORT_STOP              0   /* parada externa (no se registra como aborto: sin alarma propia) */
#define SDF_ABORT_OVERPRESSURE_SW   1
#define SDF_ABORT_OVERPRESSURE_HW   2
#define SDF_ABORT_CUFF_TIMEOUT      3
#define SDF_ABORT_PUMP_FAULT        4
#define SDF_ABORT_VALVE_FAULT       5
#define SDF_ABORT_SENSING_FAULT     6
#define SDF_ABORT_SENSOR_FAULT      7
#define SDF_ABORT_LEAK              8
#define SDF_ABORT_VALVE_NO_RELEASE  9
#define SDF_ABORT_VALVE_NO_REGULATE 10

/* Fase del ciclo (SDF_EVT_ABORT, v[0]) */
#define SDF_PHASE_NONE          0
#define SDF_PHASE_ZERO          1   /* auto-cero */
#define SDF_PHASE_INFLATE       2
#define SDF_PHASE_HOLD          3   /* retención (fuga) */
#define SDF_PHASE_DEFLATE       4
#define SDF_PHASE_VENT          5   /* verificación del vaciado */

/* Trama de cierre: cuántas fallas distintas del detector se cuentan (índice = nibp_fault_t; la 0 no se usa). */
#define SDF_FAULT_SLOTS         9
#define SDF_NO_PACK_MV          0xFFFF

/* Fuente de la hora de inicio (sdf_header_info.time_source). */
#define SDF_TIME_NONE        0   /* sin hora: timestamps relativos al arranque */
#define SDF_TIME_BLE_RTC_OK  1   /* hora del navegador, escrita y verificada en el DS3231 */
#define SDF_TIME_BLE_ONLY    2   /* hora del navegador, el DS3231 no quedó verificado */

/* Máscara de canales (sdf_header_info.channel_mask). */
#define SDF_CH_ECG           0x01
#define SDF_CH_PRS_DC        0x02
#define SDF_CH_PRS_AC        0x04
#define SDF_CH_IMU           0x08

#define SDF_THR_COUNT        6

struct sdf_header_info {
	uint8_t  device_id[8];
	uint32_t session_id;
	uint32_t start_epoch;
	uint8_t  time_source;
	uint16_t fs_hz;               /* 250 */
	uint8_t  adc_bits;            /* 14 */
	uint8_t  channel_mask;
	uint32_t uv_per_code_x1000;   /* µV por código en el pin del ADC (fondo de escala 3.6 V) x 1000 */
	uint16_t prs_fs_hz;           /* 50 */
	/* Umbrales vigentes: taquicardia, bradicardia, PAS alta, PAD alta, PAS baja, batería baja. */
	uint16_t thr[SDF_THR_COUNT];
	uint8_t  fw[3];               /* mayor, menor, parche */
	uint8_t  battery_pct;         /* 0xFF = sin dato */
	uint32_t free_mb;             /* espacio libre al abrir; 0xFFFFFFFF = desconocido */
	/* Versión 3: lo que el análisis local (Nodo) y el offline necesitan para convertir la presión sin conocer
	 * el firmware que grabó. mmHg = (mV_DC - cero_del_ciclo) / mV_por_mmHg; el cero del ciclo sale de la
	 * ventana de auto-cero grabada al inicio de cada ciclo (o del evento SDF_EVT_SENSOR code 0). */
	uint8_t  file_seq;            /* archivo dentro de la sesión (0 = primero; +1 por reapertura tras error) */
	uint32_t prs_zero_mv_x100;    /* cero de la recta DC, mV x 100 (19080 = 190,80 mV) */
	uint32_t prs_mv_per_mmhg_x10000; /* pendiente de la recta DC, mV/mmHg x 10000 (83333) */
	uint16_t prs_ac_gain_x100;    /* ganancia nominal de la ruta AC x 100 */
	uint16_t prs_hw_cut_x10;      /* disparo nominal del corte por hardware, mmHg x 10 */
};

struct sdf_close_info {
	uint32_t end_epoch;
	uint8_t  reason;              /* SD_STOP_* de telemetry.h */
	uint32_t total_samples;       /* muestras de ECG producidas (índice siguiente al último) */
	uint32_t frames;              /* tramas escritas en el archivo (todas las clases, sin esta) */
	uint32_t dropped_blocks;      /* bloques de ECG y de presión perdidos (= dropped_ecg + dropped_prs) */
	uint32_t write_errors;
	uint32_t max_latency_ms;      /* mayor duración de una escritura de trama */

	/* Presión (solo con NIBP activo; en cero si no). Un slot cuenta en *_total cuando se intenta o se omite
	 * por una guarda y en *_valid cuando termina con PAM/PAS/PAD válidos. La medición de arranque no cuenta. */
	uint16_t prs_valid_day, prs_total_day;
	uint16_t prs_valid_night, prs_total_night;
	uint16_t cyc_skipped_guard;   /* omitidos por una guarda (estado, batería, SAADC) */
	uint16_t cyc_skipped_late;    /* slots perdidos por tiempo */
	uint16_t cyc_aborted;         /* abortados por falla (no cuenta las paradas de sesión) */
	uint16_t cyc_retries;
	uint16_t aborted_by_fault[SDF_FAULT_SLOTS];   /* abortos por cada falla del detector (índice = nibp_fault_t) */
	uint16_t safety_aborts;       /* sobrepresión (HW/SW) y manga presurizada > 180 s */

	/* Pérdidas y energía. */
	uint32_t dropped_ecg;         /* bloques de ECG que no entraron en la cola o se descartaron en ERROR */
	uint32_t dropped_prs;         /* grupos de presión, ídem */
	uint32_t dropped_events;      /* eventos que no entraron en la cola o no cupieron en la trama */
	uint16_t min_pack_mv;         /* tensión mínima del pack en la sesión, mV (SDF_NO_PACK_MV = sin dato) */
	uint16_t saadc_hw_timeouts;   /* esperas de STOP/START del SAADC agotadas */
};

struct sdf_event {
	uint32_t t;
	uint8_t  kind;                /* SDF_EVT_* */
	uint8_t  code;
	int16_t  v[3];
};

/* Valor físico x escala como i16 con saturación; NaN -> SDF_NAN_I16. */
static inline int16_t sdf_scale_i16(float v, float scale)
{
	if (v != v) {
		return SDF_NAN_I16;
	}
	const float x = v * scale;

	if (x >= 32767.0f) {
		return 32767;
	}
	if (x <= -32767.0f) {
		return -32767;
	}
	return (int16_t)(x >= 0.0f ? x + 0.5f : x - 0.5f);
}

/* Cierra una trama cuyo payload (f[10..509]) ya está armado: escribe sync, tipo, banderas, t_unix, idx
 * y el CRC. */
void sdf_finish(uint8_t f[SDF_FRAME_SIZE], uint8_t type, uint8_t flags, uint32_t t_unix, uint32_t idx);

/* Trama de encabezado completa. */
void sdf_build_header(uint8_t f[SDF_FRAME_SIZE], uint32_t t_unix, const struct sdf_header_info *h);

/* Trama de cierre completa. */
void sdf_build_close(uint8_t f[SDF_FRAME_SIZE], uint32_t t_unix, const struct sdf_close_info *c);

/* Trama de eventos con n registros (1..SDF_EVENTS_PER_FRAME). */
void sdf_build_events(uint8_t f[SDF_FRAME_SIZE], uint32_t t_unix, uint32_t counter,
		      const struct sdf_event *ev, unsigned n);

/* Trama de presión con n muestras (1..SDF_PRS_PER_FRAME). */
void sdf_build_pressure(uint8_t f[SDF_FRAME_SIZE], uint8_t flags, uint32_t t_unix, uint32_t idx,
			unsigned n, const uint16_t *dc, const uint16_t *ac);

/* Trama de ECG: se arma con sdf_ecg_begin() (payload entero en 0xFFFF), se rellena con
 * sdf_ecg_put() y se cierra con sdf_finish(f, SDF_TYPE_ECG, ...). pos + n <= SDF_ECG_PER_FRAME. */
void sdf_ecg_begin(uint8_t f[SDF_FRAME_SIZE]);
void sdf_ecg_put(uint8_t f[SDF_FRAME_SIZE], unsigned pos, const uint16_t *s, unsigned n);

/* Comprueba sync y CRC de una trama de 512 B. */
bool sdf_frame_ok(const uint8_t f[SDF_FRAME_SIZE]);

#endif /* SD_FORMAT_H_ */
