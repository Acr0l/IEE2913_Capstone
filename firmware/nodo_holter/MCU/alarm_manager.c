#include "alarm_manager.h"
#include "telemetry.h"
#include "ble_gatt.h"
#include "rtc_time.h"
#include "storage_sd.h"
#include "ui_oled.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(alarm_manager, LOG_LEVEL_INF);

/* ============================================================================
 *  Ciclo de vida de una alarma
 *
 *    1) raise(code) con la alarma INACTIVA -> evento NUEVO: pasa a ACTIVA, queda en la lista
 *       de pendientes de ACK, se registra en la SD (timestamp del MCU), se
 *       enciende el OLED y se encola la notificación BLE (ver "Notificación BLE diferida").
 *    2) raise(code) con la alarma ya ACTIVA -> no hace nada (la condición sigue sostenida).
 *    3) clear(code): la condición terminó (con el margen de histéresis que aplica el llamador,
 *       ALARM_HYST_*). La alarma pasa a INACTIVA. Si la condición reaparece, el paso 1 se repite:
 *       se notifica una vez más, SIEMPRE, aunque el ACK del evento anterior no haya llegado.
 *    4) on_ack(code): el Nodo confirmó la alarma. Se quita de las pendientes de reenvío y se
 *       registra el ACK en la SD con el timestamp del MCU (momento de RECEPCIÓN; el Nodo NO envía
 *       timestamp). El ACK no interviene en cuándo se levanta o se notifica una alarma.
 *
 *  La lista de pendientes de ACK solo sirve para la ráfaga de reenvío al reconectar el BLE
 *  (MON-5): una alarma pendiente se reenvía al reconectar; nada más depende de ella.
 *
 *  Notificación BLE diferida: raise() se invoca desde el hilo de Análisis, el de servicio I2C
 *  (batería) y la workqueue de lead-off. En Zephyr, bt_gatt_notify() espera sin plazo un buffer
 *  ATT salvo que se llame desde la workqueue del sistema (bt_att_chan_create_pdu), donde no
 *  espera y devuelve -ENOMEM. Si el enlace está atascado, notificar desde esos hilos los
 *  bloquearía (el anillo del SAADC se desborda en 1,6 s y el aviso local saldría tarde). Por eso
 *  el aviso local (OLED) se dispara primero y la notificación BLE se encola y la envía
 *  un trabajo de la workqueue del sistema, con reintentos si no hay buffer.
 * ============================================================================ */

#define PENDING_ACK_CAPACITY 16
#define ALARM_CODE_SPACE     0x20   /* códigos 0x00-0x1F */

#define NOTIFY_RETRY_MS      100
#define NOTIFY_MAX_RETRIES   50     /* 5 s; después queda en las pendientes de ACK (reenvío al reconectar) */

static uint8_t pending_ack[PENDING_ACK_CAPACITY];
static uint8_t pending_ack_count;
static bool    alarm_active[ALARM_CODE_SPACE];
static uint8_t src_mask[ALARM_CODE_SPACE];   /* fuentes activas por alarma (ALM_SRC_*), bajo pending_mutex */
static struct k_mutex pending_mutex;   /* protege también notify_q, settling y suppressed */

/* Estabilización del ECG: ver alarm_manager_begin_settling(). */
static bool settling;
static bool suppressed[ALARM_CODE_SPACE];

/* Cola FIFO de notificaciones BLE por enviar (sin repetidos) y su trabajo. */
static uint8_t notify_q[PENDING_ACK_CAPACITY];
static uint8_t notify_count;
static uint8_t notify_retries;
static struct k_work_delayable notify_work;

/* Con pending_mutex tomado. */
static bool pending_contains(uint8_t code)
{
	for (uint8_t i = 0; i < pending_ack_count; i++) {
		if (pending_ack[i] == code) {
			return true;
		}
	}
	return false;
}

/* Con pending_mutex tomado. Devuelve false si no hay espacio. */
static bool pending_add(uint8_t code)
{
	if (pending_contains(code)) {
		return true;
	}
	if (pending_ack_count >= PENDING_ACK_CAPACITY) {
		LOG_WRN("Búfer de alarmas pendientes de ACK lleno, 0x%02x no se reenviará al reconectar",
			code);
		return false;
	}
	pending_ack[pending_ack_count++] = code;
	return true;
}

/* Con pending_mutex tomado. */
static void pending_remove(uint8_t code)
{
	for (uint8_t i = 0; i < pending_ack_count; i++) {
		if (pending_ack[i] == code) {
			for (uint8_t j = i; j < pending_ack_count - 1; j++) {
				pending_ack[j] = pending_ack[j + 1];
			}
			pending_ack_count--;
			break;
		}
	}
}

/* Timestamp SIEMPRE del RTC del MCU (rtc_time_now_unix), nunca del Nodo. */
static void log_to_sd(uint8_t kind, uint8_t code)
{
	/* Crítico: se escribe y sincroniza de inmediato. No bloqueante: si la cola de eventos está llena se
	 * prioriza no detener al llamador (puede ser el hilo de Análisis); el evento perdido queda contado.
	 * Con la SD desactivada descarta el evento. */
	(void)storage_put_event(kind, code, rtc_time_now_unix(), NULL, true);
}

/* Encola una notificación BLE y despierta el trabajo que la envía. No bloquea. */
static void notify_enqueue(uint8_t code)
{
	bool queued = false;

	k_mutex_lock(&pending_mutex, K_FOREVER);
	for (uint8_t i = 0; i < notify_count; i++) {
		if (notify_q[i] == code) {
			queued = true;   /* ya está por enviarse */
			break;
		}
	}
	if (!queued) {
		if (notify_count < PENDING_ACK_CAPACITY) {
			notify_q[notify_count++] = code;
			queued = true;
		} else {
			LOG_WRN("Cola de notificaciones de alarma llena: 0x%02x no se envía ahora",
				code);
		}
	}
	k_mutex_unlock(&pending_mutex);

	if (queued) {
		(void)k_work_schedule(&notify_work, K_NO_WAIT);
	}
}

/* Workqueue del sistema: envía las notificaciones encoladas, en orden. */
static void notify_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	for (;;) {
		uint8_t code;

		k_mutex_lock(&pending_mutex, K_FOREVER);
		if (notify_count == 0U) {
			k_mutex_unlock(&pending_mutex);
			notify_retries = 0;
			return;
		}
		code = notify_q[0];
		k_mutex_unlock(&pending_mutex);

		const int rc = ble_gatt_notify_alarm(code);

		if ((rc == -ENOMEM || rc == -EAGAIN) && notify_retries < NOTIFY_MAX_RETRIES) {
			notify_retries++;
			(void)k_work_reschedule(&notify_work, K_MSEC(NOTIFY_RETRY_MS));
			return;
		}
		if (rc != 0) {
			LOG_WRN("Alarma 0x%02x no notificada (rc=%d): se reenviará al reconectar", code, rc);
		}
		notify_retries = 0;

		k_mutex_lock(&pending_mutex, K_FOREVER);
		notify_count--;
		memmove(notify_q, notify_q + 1, notify_count);
		k_mutex_unlock(&pending_mutex);
	}
}

void alarm_manager_init(void)
{
	k_mutex_init(&pending_mutex);
	pending_ack_count = 0;
	notify_count = 0;
	notify_retries = 0;
	settling = false;
	memset(alarm_active, 0, sizeof(alarm_active));
	memset(src_mask, 0, sizeof(src_mask));
	memset(suppressed, 0, sizeof(suppressed));
	k_work_init_delayable(&notify_work, notify_work_handler);
}

static bool is_settling_alarm(uint8_t code)
{
	return code == ALM_LEAD_OFF || code == ALM_MALA_CALIDAD;
}

void alarm_manager_raise(uint8_t code)
{
	if (is_settling_alarm(code)) {
		bool defer;

		k_mutex_lock(&pending_mutex, K_FOREVER);
		defer = settling;
		if (defer) {
			suppressed[code] = true;
		}
		k_mutex_unlock(&pending_mutex);
		if (defer) {
			return;
		}
	}

	/* La alarma queda ACTIVA (visible en OLED/Slow_Telemetry) mientras dure la condición. */
	telemetry_add_alarm(code);

	if (code >= ALARM_CODE_SPACE) {
		return;
	}

	bool is_new_event;

	k_mutex_lock(&pending_mutex, K_FOREVER);
	is_new_event = !alarm_active[code];
	if (is_new_event) {
		alarm_active[code] = true;
		(void)pending_add(code);   /* para la ráfaga de reenvío al reconectar (MON-5) */
	}
	k_mutex_unlock(&pending_mutex);

	if (!is_new_event) {
		return;   /* condición sostenida: la alarma ya está activa y notificada */
	}

	log_to_sd(SDF_EVT_ALARM, code);   /* timestamp de generación (MCU) */
	ui_oled_notify_alarm(code);            /* ALM-4: enciende el OLED con el código (la interfaz no tiene buzzer) */
	notify_enqueue(code);                  /* BLE: lo envía la workqueue del sistema */
	LOG_INF("Alarma levantada: 0x%02x", code);
}

void alarm_manager_clear(uint8_t code)
{
	telemetry_remove_alarm(code);

	if (code < ALARM_CODE_SPACE) {
		k_mutex_lock(&pending_mutex, K_FOREVER);
		alarm_active[code] = false;   /* la próxima vez que se levante será un evento nuevo */
		suppressed[code] = false;     /* la condición ya no está: nada que levantar al cerrar la ventana */
		k_mutex_unlock(&pending_mutex);
	}
}

void alarm_manager_raise_src(uint8_t code, uint8_t src)
{
	if (code < ALARM_CODE_SPACE) {
		k_mutex_lock(&pending_mutex, K_FOREVER);
		src_mask[code] |= src;
		k_mutex_unlock(&pending_mutex);
	}
	alarm_manager_raise(code);
}

void alarm_manager_clear_src(uint8_t code, uint8_t src)
{
	uint8_t left = 0;

	if (code < ALARM_CODE_SPACE) {
		k_mutex_lock(&pending_mutex, K_FOREVER);
		src_mask[code] &= (uint8_t)~src;
		left = src_mask[code];
		k_mutex_unlock(&pending_mutex);
	}
	if (left == 0U) {
		alarm_manager_clear(code);   /* ninguna fuente sigue activa */
	}
}

void alarm_manager_begin_settling(void)
{
	k_mutex_lock(&pending_mutex, K_FOREVER);
	settling = true;
	memset(suppressed, 0, sizeof(suppressed));
	k_mutex_unlock(&pending_mutex);
}

void alarm_manager_end_settling(void)
{
	bool again[ALARM_CODE_SPACE];

	k_mutex_lock(&pending_mutex, K_FOREVER);
	settling = false;
	memcpy(again, suppressed, sizeof(again));
	memset(suppressed, 0, sizeof(suppressed));
	k_mutex_unlock(&pending_mutex);

	for (uint8_t c = 0; c < ALARM_CODE_SPACE; c++) {
		if (again[c]) {
			alarm_manager_raise(c);
		}
	}
}

void alarm_manager_reset(void)
{
	const bool comms = alarm_active[ALM_PERDIDA_COMMS];

	(void)k_work_cancel_delayable(&notify_work);

	k_mutex_lock(&pending_mutex, K_FOREVER);
	pending_ack_count = 0;
	notify_count = 0;
	notify_retries = 0;
	memset(alarm_active, 0, sizeof(alarm_active));
	memset(src_mask, 0, sizeof(src_mask));
	memset(suppressed, 0, sizeof(suppressed));
	settling = false;
	alarm_active[ALM_PERDIDA_COMMS] = comms;
	if (comms) {
		(void)pending_add(ALM_PERDIDA_COMMS);
	}
	k_mutex_unlock(&pending_mutex);

	telemetry_clear_alarms_except(comms ? ALM_PERDIDA_COMMS : 0);
}

void alarm_manager_on_ack(uint8_t code)
{
	bool was_pending;

	k_mutex_lock(&pending_mutex, K_FOREVER);
	was_pending = pending_contains(code);
	pending_remove(code);
	k_mutex_unlock(&pending_mutex);

	if (!was_pending) {
		LOG_WRN("ACK ignorado para 0x%02x: no estaba pendiente", code);
		return;
	}

	log_to_sd(SDF_EVT_ACK, code);   /* timestamp de RECEPCIÓN del ACK (MCU) */
	LOG_INF("ACK recibido para alarma 0x%02x", code);
}

void alarm_manager_flush_pending_on_reconnect(void)
{
	uint8_t copy[PENDING_ACK_CAPACITY];
	uint8_t count;

	k_mutex_lock(&pending_mutex, K_FOREVER);
	count = pending_ack_count;
	memcpy(copy, pending_ack, count);
	k_mutex_unlock(&pending_mutex);

	for (uint8_t i = 0; i < count; i++) {
		notify_enqueue(copy[i]);
	}
	if (count > 0) {
		LOG_INF("Reenviadas %u alarmas pendientes de ACK tras reconexión", count);
	}
}
