#include "session.h"
#include "app_config.h"
#include "telemetry.h"
#include "state_machine.h"
#include "alarm_manager.h"
#include "battery_monitor.h"
#include "ble_gatt.h"
#include "i2c_bus.h"
#include "lead_off.h"
#include "nibp_control.h"
#include "nvs_thresholds.h"
#include "rtc_time.h"
#include "storage_sd.h"
#include "ui_oled.h"
#include "vcc.h"
#include "reset_diag.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(session, LOG_LEVEL_INF);

#define SESSION_STACK_SIZE 2048
K_THREAD_STACK_DEFINE(session_stack, SESSION_STACK_SIZE);
static struct k_thread session_tid;

enum { CMD_NONE = 0, CMD_START, CMD_STOP, CMD_ERASE_SD };

static K_SEM_DEFINE(cmd_sem, 0, 4);
static volatile uint8_t pending_cmd;
static volatile bool shutdown_requested;
static rtc_datetime_t pending_time;
static atomic_t busy;                    /* 1 mientras hay un inicio, una parada o un borrado en curso */
static struct k_work_delayable settle_end_work;

static void power_domain_off(void);

/* Resultado del inicio para el Nodo (Slow_Telemetry[42-44]). */
static void set_start_result(uint8_t res, uint8_t batt_pct)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.start_result = res;
	g_telemetry.start_batt_pct = batt_pct;
	g_telemetry.start_seq++;
	k_mutex_unlock(&g_telemetry_mutex);
	ble_gatt_request_slow_telemetry();
}

/* ---------------------------------------------------------------------------
 *  Fin de la estabilización del ECG (workqueue del sistema)
 * --------------------------------------------------------------------------- */
static void settle_end_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	alarm_manager_end_settling();   /* levanta 0x10 / 0x12 si la condición sigue */
	lead_off_reevaluate();

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.ecg_settling = false;
	k_mutex_unlock(&g_telemetry_mutex);
	ble_gatt_request_slow_telemetry();
	LOG_INF("ECG estabilizado: alarmas de electrodo y de calidad habilitadas");
}

/* ---------------------------------------------------------------------------
 *  Secuencias
 * --------------------------------------------------------------------------- */
static void do_start(const rtc_datetime_t *t)
{
	LOG_INF("Inicio del monitoreo: %04u-%02u-%02u %02u:%02u:%02u", t->year, t->month, t->day,
		t->hour, t->minute, t->second);

	/* Si el MCU se reinicia de aquí en adelante, la sesión queda marcada como interrumpida. */
	nvs_session_store(true);

	k_msleep(VCC_ON_DELAY_MS);
	vcc_on();
	k_msleep(VCC_SETTLE_MS);   /* DS3231, SSD1306, ADS1115 y microSD alcanzan su régimen */

	if (state_machine_get() == SYS_STATE_SAFE_SHUTDOWN) {
		LOG_WRN("Inicio abortado: Apagado Seguro");
		return;   /* el Apagado Seguro corta VCC a continuación */
	}

	(void)i2c_bus_resume();

	/* Todo parte limpio: sin alarmas de una sesión anterior, ventana de estabilización abierta. */
	alarm_manager_reset();
	alarm_manager_begin_settling();

	/* Batería ACTUAL (la de un monitoreo anterior ya se olvidó: battery_monitor_forget). Solo se informa: el
	 * monitoreo inicia SIEMPRE, con la batería baja o sin poder leerla (ADS1115 ausente, bus, implausible,
	 * tiempo). Si el pack está de verdad agotado lo resuelve el Apagado Seguro de battery_monitor.c, igual que
	 * durante cualquier sesión; sin lectura, battery_monitor.c sigue reintentando hasta lograrla. */
	battery_monitor_reset_min();   /* la mínima del pack que informa la trama de cierre es la de esta sesión */
	const int brc = battery_monitor_request_now(K_MSEC(START_BATT_REQUEST_TIMEOUT_MS));
	const uint8_t bpct = (brc == 0) ? battery_monitor_last_pct(START_BATT_REQUEST_TIMEOUT_MS + 1000U)
					: BATTERY_NO_DATA;

	if (state_machine_get() == SYS_STATE_SAFE_SHUTDOWN) {
		LOG_WRN("Inicio abortado: Apagado Seguro (batería agotada confirmada)");
		return;   /* el Apagado Seguro corta VCC a continuación */
	}
	if (bpct == BATTERY_NO_DATA) {
		LOG_WRN("Inicio sin lectura de batería (rc=%d): se inicia igual y se sigue reintentando", brc);
	}
	set_start_result(START_RES_OK, bpct);
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	const bool prev_interrupted = g_telemetry.session_interrupted;

	g_telemetry.session_interrupted = false;   /* ya empezó otra sesión: el aviso cumplió su función */
	g_telemetry.ecg_settling = true;
	g_telemetry.time_programmed = false;
	k_mutex_unlock(&g_telemetry_mutex);

	lead_off_enable();
	state_machine_set(SYS_STATE_ECG_ACQUISITION);   /* arranca SAADC y el hilo de Análisis */
	k_work_reschedule(&settle_end_work, K_MSEC(ECG_SETTLE_MS));

	/* Hora del navegador -> DS3231, escrita y verificada. Si falla, la sesión sigue igual: las tramas de la SD
	 * llevan la bandera "hora inválida" y el planificador de presión usa su periodo fijo, mientras rtc_time.c
	 * reintenta la programación cada RTC_RESYNC_PERIOD_MS; cuando lo logra, él mismo sube
	 * g_telemetry.time_programmed y todo vuelve a la hora del RTC. */
	const int rc = rtc_time_program(t);

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.time_programmed = (rc == 0);
	k_mutex_unlock(&g_telemetry_mutex);

	if (bpct == BATTERY_NO_DATA) {
		i2c_bus_kick_task("battery", BATTERY_START_SAMPLE_DELAY_MS);   /* otro intento enseguida */
	}
	ui_oled_session_start(t);
	if (storage_open(rtc_time_now_unix(), rc == 0, battery_monitor_last_pct(BATTERY_START_CHECK_MAX_AGE_MS)) &&
	    prev_interrupted) {
		/* El aviso queda también en el archivo: la sesión anterior terminó por un reinicio, y por qué
		 * (v[0] = RESET_KIND_*, v[1] = detalle; ver reset_diag.h). */
		const int16_t rv[3] = { (int16_t)reset_diag_kind(), (int16_t)reset_diag_detail(), 0 };

		(void)storage_put_event(SDF_EVT_SESSION, SDF_SESSION_PREV_INTERRUPTED, rtc_time_now_unix(), rv, false);
	}

	ble_gatt_request_slow_telemetry();
}

/* Apaga todo el dominio VCC y deja el Holter en su estado de Reposo. Con la SD y el OLED ya cerrados. */
static void power_domain_off(void)
{
	(void)k_work_cancel_delayable(&settle_end_work);
	lead_off_disable();
	alarm_manager_reset();
	telemetry_reset_measurements();
	rtc_time_invalidate();
	(void)i2c_bus_suspend();
	vcc_off();
	battery_monitor_forget();   /* la batería de esta sesión no condiciona la siguiente: se mide al iniciar */
	nvs_session_store(false);   /* cierre ordenado */
	ble_gatt_request_slow_telemetry();
}

static void do_stop(void)
{
	LOG_INF("Parada del monitoreo");

	/* Paso 0 (plan §7): primero se cortan bomba y válvula y se apaga el riel, ANTES de detener el ECG;
	 * así la manga no queda presurizada mientras el SAADC (y con él el corte SW) deja de muestrear. Se
	 * repite tras el cambio de estado por si el hilo NIBP alcanzó a mover algo entre medio. */
	nibp_control_emergency_stop();
	state_machine_set(SYS_STATE_REPOSO);   /* detiene el ECG */
	nibp_control_emergency_stop();         /* idempotente (no hace nada con NIBP inactivo) */
	k_msleep(SESSION_DRAIN_MS);            /* el buffer que estaba en proceso termina de encolarse */

	if (!storage_close(SD_STOP_NORMAL, SESSION_STOP_SD_TIMEOUT_MS)) {
		LOG_WRN("La SD no terminó de cerrar a tiempo");
	}
	ui_oled_power_down();
	power_domain_off();
}

static void do_shutdown(void)
{
	LOG_WRN("Apagado Seguro: batería crítica");

	/* Primero el ciclo de presión (libera pack y manga), después el resto (plan §6.3). */
	nibp_control_emergency_stop();
	state_machine_set(SYS_STATE_SAFE_SHUTDOWN);   /* detiene el ECG y muestra la pantalla de apagado */
	nibp_control_emergency_stop();
	k_msleep(SESSION_DRAIN_MS);

	if (!storage_close(SD_STOP_SAFE_SHUTDOWN, SESSION_STOP_SD_TIMEOUT_MS)) {
		LOG_WRN("La SD no terminó de cerrar a tiempo");
	}
	k_msleep(SHUTDOWN_SCREEN_MS);   /* la alarma 0x11 sale por BLE y la pantalla se ve unos segundos */
	ui_oled_power_down();
	power_domain_off();
}

static void set_erase_state(uint8_t st, uint16_t files)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.sd_erase_state = st;
	g_telemetry.sd_erase_files = files;
	k_mutex_unlock(&g_telemetry_mutex);
	ble_gatt_request_slow_telemetry();
}

/* Borrado de la microSD en Reposo: la SD está en el dominio VCC, así que se enciende solo para esto. */
static void do_erase_sd(void)
{
	LOG_INF("Borrado de la microSD pedido por el Nodo");
	set_erase_state(SD_ERASE_RUNNING, 0U);
	vcc_on();
	k_msleep(VCC_SETTLE_MS);

	uint32_t files = 0U, free_mb = 0U;
	const int rc = storage_erase_all(SD_ERASE_TIMEOUT_MS, &files, &free_mb);

	vcc_off();
	if (rc == 0) {
		LOG_INF("microSD: %u archivo(s) .BIN borrado(s), %u MB libres", (unsigned)files, (unsigned)free_mb);
	} else {
		LOG_WRN("microSD: el borrado falló (rc=%d, %u borrado(s))", rc, (unsigned)files);
	}
	set_erase_state(rc == 0 ? SD_ERASE_OK : SD_ERASE_FAIL, (uint16_t)MIN(files, 0xFFFFU));
}

static void session_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_sem_take(&cmd_sem, K_FOREVER);

		const uint8_t cmd = pending_cmd;

		pending_cmd = CMD_NONE;
		if (cmd == CMD_START) {
			do_start(&pending_time);
		} else if (cmd == CMD_STOP) {
			do_stop();
		} else if (cmd == CMD_ERASE_SD) {
			do_erase_sd();
		}
		if (shutdown_requested) {
			shutdown_requested = false;
			do_shutdown();
		}
		atomic_set(&busy, 0);
	}
}

/* ---------------------------------------------------------------------------
 *  API
 * --------------------------------------------------------------------------- */
void session_init(void)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.session_interrupted = nvs_session_interrupted_at_boot();
	k_mutex_unlock(&g_telemetry_mutex);

	k_work_init_delayable(&settle_end_work, settle_end_handler);
	k_thread_create(&session_tid, session_stack, SESSION_STACK_SIZE, session_thread, NULL, NULL,
			NULL, PRIO_SESSION_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&session_tid, "session");
	LOG_INF("Sesión: Holter en Reposo, VCC apagado%s",
		nvs_session_interrupted_at_boot() ? " (la sesión anterior se interrumpió)" : "");
}

session_req_t session_request_start(const rtc_datetime_t *local_time)
{
	if (local_time == NULL || !rtc_datetime_valid(local_time)) {
		return SESSION_REQ_BAD_TIME;
	}
	if (atomic_get(&busy) != 0) {
		return SESSION_REQ_BUSY;
	}

	const system_state_t st = state_machine_get();

	if (st == SYS_STATE_SAFE_SHUTDOWN) {
		return SESSION_REQ_BUSY;
	}
	if (st != SYS_STATE_REPOSO) {
		return SESSION_REQ_OK;   /* ya hay una sesión activa: no hace nada */
	}

	/* La batería no condiciona el inicio (ver do_start). */
	if (!atomic_cas(&busy, 0, 1)) {
		return SESSION_REQ_BUSY;
	}

	pending_time = *local_time;
	pending_cmd = CMD_START;
	k_sem_give(&cmd_sem);
	return SESSION_REQ_OK;
}

session_req_t session_request_stop(void)
{
	if (atomic_get(&busy) != 0) {
		return SESSION_REQ_BUSY;
	}
	if (state_machine_get() == SYS_STATE_REPOSO || state_machine_get() == SYS_STATE_SAFE_SHUTDOWN) {
		return SESSION_REQ_OK;   /* ya detenido */
	}
	if (!atomic_cas(&busy, 0, 1)) {
		return SESSION_REQ_BUSY;
	}
	pending_cmd = CMD_STOP;
	k_sem_give(&cmd_sem);
	return SESSION_REQ_OK;
}

session_req_t session_request_erase_sd(void)
{
	if (atomic_get(&busy) != 0) {
		return SESSION_REQ_BUSY;
	}
	const system_state_t st = state_machine_get();

	if (st == SYS_STATE_SAFE_SHUTDOWN) {
		return SESSION_REQ_BUSY;
	}
	if (st != SYS_STATE_REPOSO) {
		return SESSION_REQ_NOT_IDLE;
	}
	if (!atomic_cas(&busy, 0, 1)) {
		return SESSION_REQ_BUSY;
	}
	pending_cmd = CMD_ERASE_SD;
	k_sem_give(&cmd_sem);
	return SESSION_REQ_OK;
}

void session_request_safe_shutdown(void)
{
	if (state_machine_get() == SYS_STATE_SAFE_SHUTDOWN) {
		return;   /* ya en curso */
	}
	/* El estado cambia de inmediato (corta el ECG y la pantalla de apagado); el cierre ordenado
	 * lo hace el hilo de sesión, a continuación de lo que esté haciendo. */
	state_machine_set(SYS_STATE_SAFE_SHUTDOWN);
	shutdown_requested = true;
	k_sem_give(&cmd_sem);
}
