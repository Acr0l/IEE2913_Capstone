#ifndef SAADC_STREAM_H_
#define SAADC_STREAM_H_

#include <zephyr/kernel.h>
#include <stdint.h>
#include <stdbool.h>

/* ============================================================================
 *  saadc_stream.h — Adquisición autónoma por hardware:
 *
 *      TIMER3 --COMPARE0--> PPI --> SAADC.TASKS_SAMPLE       (250 Hz exactos)
 *      SAADC  --EVENTS_END--> PPI --> SAADC.TASKS_START      (siguiente buffer)
 *      SAADC  --EasyDMA--> RAM (anillo de SAADC_NBUF buffers)
 *
 *  La CPU no interviene en el muestreo: cada disparo del temporizador hace que
 *  el SAADC convierta SAADC_OVERSAMPLE (x16) veces cada canal habilitado
 *  (modo Burst), promedie en hardware y deposite UN valor por canal en RAM vía
 *  EasyDMA. Solo cuando un buffer completo está listo (evento END) se entra a
 *  una ISR de nivel SAADC_IRQ_PRIO, que únicamente registra qué buffer se
 *  completó y lo publica en una cola hacia el hilo de Análisis.
 *
 *  Dos modos, conmutados SIN pérdida de muestras de ECG:
 *    - solo ECG      : CH[0]; buffers de 50 tramas de 1 canal (200 ms). 5 Hz
 *                      de ISR, alineado con Fast_Telemetry.
 *    - ECG + NIBP    : CH[0..2] = [ecg][dc][ac]; buffers de 5 tramas (20 ms).
 *                      Cada buffer = 1 muestra de presión a 50 Hz (promedio de
 *                      5 tramas, decimación 250 -> 50 Hz).
 *  El cambio de modo se aplica en el instante en que arranca un buffer nuevo
 *  (recién vaciado), dentro de la ISR, mientras el SAADC está ocioso.
 *
 *  Este módulo es el ÚNICO dueño de SAADC, TIMER3 y de dos canales PPI (asignados
 *  con nrfx_gppi_conn_alloc, que respeta los canales reservados por el
 *  controlador BLE de Zephyr). No debe usarse CONFIG_ADC (&adc = disabled).
 * ============================================================================ */

/* Buffer completo entregado por la ISR. `data` apunta al anillo EasyDMA:
 * frames intercalados [ecg] o [ecg][dc][ac] (int16, código ADC, puede ser
 * levemente negativo por ruido cerca de 0). */
typedef struct {
	const int16_t *data;
	uint32_t       seq;      /* nº de buffer completado (creciente) */
	uint32_t       idx0;     /* índice de la PRIMERA trama del buffer, en unidades de 250 Hz, contado desde
	                          * saadc_stream_start() (plan §4.5, paso 8). Lo mantiene la ISR sumando `frames`
	                          * por cada buffer completado, perdido o no: un buffer descartado deja un SALTO
	                          * de idx0 y no desfasa nada. Es la base de tiempo común de ECG y presión. */
	uint8_t        nch;      /* 1 (solo ECG) o 3 (ECG + presión DC + AC) */
	uint8_t        frames;   /* tramas por buffer: 50 (ECG) o 5 (NIBP) */
#ifdef CONFIG_HOLTER_DIAG
	uint32_t       isr_cyc;  /* DWT->CYCCNT en la ISR de fin de buffer (solo diagnóstico) */
#endif
} saadc_batch_t;

/* Muestra de presión a 50 Hz para el hilo de Control NIBP (códigos ADC). */
typedef struct {
	uint16_t dc;     /* ruta DC (tendencia de presión de la manga) */
	uint16_t ac;     /* ruta AC (oscilaciones, ya pasa-banda por hardware) */
	uint32_t idx0;   /* idx0 del buffer del que sale (unidades de 250 Hz): muestras consecutivas distan
	                  * SAADC_NIBP_DECIMATION (5); un salto mayor = muestra perdida */
} saadc_nibp_sample_t;

typedef struct {
	uint32_t batches;         /* buffers completados */
	uint32_t dropped;         /* buffers descartados: cola hacia Análisis llena */
	uint32_t overruns;        /* buffers que Análisis procesó demasiado tarde */
	uint32_t nibp_dropped;    /* muestras de 50 Hz descartadas: cola NIBP llena */
	uint32_t mode_switches;   /* cambios ECG <-> ECG+NIBP */
	uint32_t hw_timeouts;     /* esperas de STOP/START agotadas (no debería ocurrir) */
	uint32_t q_peak;          /* pico de ocupación de la cola hacia Análisis (desde el inicio de sesión) */
	uint32_t q_used;          /* ocupación actual de esa cola */
} saadc_stream_stats_t;

/* Asigna los canales PPI y conecta la IRQ. Una vez, al arrancar. */
int saadc_stream_init(void);

/* Arranca el muestreo (modo solo ECG): pide HFXO (base de tiempo exacta),
 * habilita y calibra el SAADC, arma el anillo EasyDMA y lanza el TIMER.
 * Idempotente. Seguro de llamar desde cualquier hilo (no desde una ISR). */
int  saadc_stream_start(void);

/* Detiene TIMER, PPI y SAADC (y libera HFXO). Idempotente. */
void saadc_stream_stop(void);

bool saadc_stream_running(void);

/* Espera el siguiente buffer completo. 0 = ok, -EAGAIN = timeout. */
int  saadc_stream_get_batch(saadc_batch_t *b, k_timeout_t timeout);

/* false si, mientras se procesaba, el hardware ya reutilizó ese buffer
 * (el hilo consumidor llegó tarde): los datos pudieron corromperse. */
bool saadc_stream_batch_valid(const saadc_batch_t *b);

/* Promedia las tramas de un buffer ECG+NIBP y publica UNA muestra de 50 Hz
 * hacia saadc_stream_read_nibp(). No-op si b->nch != 3. Lo llama el consumidor. */
void saadc_stream_publish_nibp(const saadc_batch_t *b);

/* Activa/desactiva los canales de presión. Bloquea hasta que el cambio esté
 * aplicado en hardware (<= wait_ms). 0 = ok, -ETIMEDOUT, -ENODEV (parado). */
int  saadc_stream_set_nibp(bool on, uint32_t wait_ms);

/* Siguiente muestra de presión de 50 Hz (bloquea hasta `timeout`).
 * 0 = ok, -EAGAIN = timeout. */
int  saadc_stream_read_nibp(saadc_nibp_sample_t *s, k_timeout_t timeout);

void saadc_stream_get_stats(saadc_stream_stats_t *out);

#endif /* SAADC_STREAM_H_ */
