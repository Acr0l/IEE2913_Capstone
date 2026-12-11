#include "battery_monitor.h"
#include "i2c_bus.h"
#include "telemetry.h"
#include "alarm_manager.h"
#include "state_machine.h"
#include "nvs_thresholds.h"
#include "rtc_time.h"
#include "storage_sd.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <math.h>

LOG_MODULE_REGISTER(battery_monitor, LOG_LEVEL_INF);

/* Una lectura bajo demanda dura el asentamiento del divisor más la conversión y el sondeo del ADS (y lo que tarde
 * el árbitro en volver a la tarea). Los plazos de quienes la piden tienen que cubrirla con margen. */
/* VT-22: dos puntos de calibración pegados dan una pendiente de puro ruido (p. ej. 12 mV de separación =
 * 2 cuentas del ADS1015 en el pack). Con puntos cercanos se calibra solo la ganancia (P1 = 0/0). */
BUILD_ASSERT((int)((BATTERY_CAL_P2_MEAS_V - BATTERY_CAL_P1_MEAS_V) * 1000.0f) >= 1000,
	     "BATTERY_CAL_*: P2 debe estar 1 V o más sobre P1; con puntos cercanos usar P1 = 0/0 (solo ganancia)");

#define BATTERY_READ_MAX_MS  (BATTERY_SETTLE_MS + BATTERY_ADS_FIRST_WAIT_MS + BATTERY_ADS_POLL_MS * BATTERY_ADS_POLL_MAX)
BUILD_ASSERT(BATTERY_READ_MAX_MS + 1000 <= START_BATT_REQUEST_TIMEOUT_MS,
	     "la lectura de batería no cabe en el plazo del inicio (session.c)");
BUILD_ASSERT(BATTERY_READ_MAX_MS + 1000 <= NIBP_BATT_REQUEST_TIMEOUT_MS,
	     "la lectura de batería no cabe en el plazo del ciclo NIBP (nibp_control.c)");

static const struct gpio_dt_spec batt_en =
	GPIO_DT_SPEC_GET(DT_ALIAS(battmeas), gpios);   /* P1.00: VDD del ADS1115 */

/* ----------------------------------------------------------------------------
 *  ADC EXTERNO = Texas Instruments ADS1115 (BATTERY_ADC_MODEL en app_config.h):
 *  16 bit, delta-sigma, 4 canales single-ended / 2 diferenciales, I2C, comparador y
 *  pin ALERT/RDY (no usados). Dirección 0x48 (pin ADDR a GND). Uso: EXCLUSIVAMENTE la
 *  batería, canal AIN0 vs GND, a la salida del divisor (BATTERY_DIVIDER_RATIO).
 *  Modo single-shot (se duerme solo tras cada conversión: ~0.5 uA en reposo).
 * ---------------------------------------------------------------------------- */

/* Registros del ADS1115 */
#define ADS_REG_CONV 0x00
#define ADS_REG_CFG  0x01
#define ADS_CFG_OS   0x80   /* bit 15 (byte alto): 1 = conversión terminada */

/* Lee la tensión (mV) a la salida del divisor con una conversión single-shot.
 * Cada transacción pasa por el árbitro (cede ante el OLED); el bus NO se retiene
 * durante la espera de la conversión. El divisor ya debe estar habilitado. */
static __maybe_unused int ads1115_read_mv(float *mv)   /* sin uso con test_batt100.conf */
{
	uint8_t w[3] = { ADS_REG_CFG, (uint8_t)(BATTERY_ADS_CONFIG >> 8),
			 (uint8_t)(BATTERY_ADS_CONFIG & 0xFF) };
	int rc = i2c_bus_write(BATTERY_ADC_I2C_ADDR, w, sizeof(w));   /* OS=1: inicia */

	if (rc != 0) {
		return rc;
	}

	k_msleep(BATTERY_ADS_FIRST_WAIT_MS);

	bool done = false;

	for (int i = 0; i < BATTERY_ADS_POLL_MAX && !done; i++) {
		uint8_t c[2];

		rc = i2c_bus_burst_read(BATTERY_ADC_I2C_ADDR, ADS_REG_CFG, c, sizeof(c));
		if (rc != 0) {
			return rc;
		}
		if (c[0] & ADS_CFG_OS) {
			done = true;
		} else {
			k_msleep(BATTERY_ADS_POLL_MS);
		}
	}
	if (!done) {
		return -ETIMEDOUT;
	}

	uint8_t d[2];

	rc = i2c_bus_burst_read(BATTERY_ADC_I2C_ADDR, ADS_REG_CONV, d, sizeof(d));
	if (rc != 0) {
		return rc;
	}

	int16_t raw = (int16_t)(((uint16_t)d[0] << 8) | d[1]);

	if (raw < 0) {
		raw = 0;
	}
	*mv = (float)raw * BATTERY_ADS_LSB_MV;
	return 0;
}

/* Curva de descarga del pack de Litio (2S): tensión del PACK (mV, ya calibrada) -> % de carga.
 * LUT de 10 puntos con interpolación lineal entre puntos; el primero (6.0 V = 0 %) coincide con
 * BATTERY_SHUTDOWN_PACK_V y el último (8.4 V = 100 %) con BATTERY_FULL_PACK_V. Debe ser
 * estrictamente creciente en mV y en %.
 * TODO-CONFIRM (paso 2 / VT-22): los valores actuales son una curva típica de celda Li-ion 2S;
 * reemplazarlos por la curva MEDIDA del pack real (descarga a corriente representativa, un punto
 * cada ~0.2-0.4 V). Es una estimación de carga, no una medición de capacidad. */
struct batt_lut_pt {
	uint16_t mv;
	uint8_t  pct;
};

static const struct batt_lut_pt batt_lut[] = {
	{ 6000,   0 },
	{ 6400,   3 },
	{ 6800,   7 },
	{ 7000,  12 },
	{ 7200,  20 },
	{ 7400,  33 },
	{ 7600,  48 },
	{ 7800,  62 },
	{ 8100,  82 },
	{ 8400, 100 },
};

#define BATT_LUT_N ARRAY_SIZE(batt_lut)

static uint8_t voltage_to_percent(float pack_voltage_v)
{
	const float mv = pack_voltage_v * 1000.0f;

	if (mv <= (float)batt_lut[0].mv) {
		return batt_lut[0].pct;
	}
	if (mv >= (float)batt_lut[BATT_LUT_N - 1].mv) {
		return batt_lut[BATT_LUT_N - 1].pct;
	}
	for (size_t i = 1; i < BATT_LUT_N; i++) {
		if (mv <= (float)batt_lut[i].mv) {
			const float x0 = (float)batt_lut[i - 1].mv;
			const float y0 = (float)batt_lut[i - 1].pct;
			const float f = (mv - x0) / ((float)batt_lut[i].mv - x0);

			return (uint8_t)(y0 + f * ((float)batt_lut[i].pct - y0) + 0.5f);
		}
	}
	return batt_lut[BATT_LUT_N - 1].pct;   /* inalcanzable */
}

static bool actuators_active(void)
{
	bool active;

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	active = (g_telemetry.pump_status != 0) || (g_telemetry.valve_status != 0);
	k_mutex_unlock(&g_telemetry_mutex);
	return active;
}

/* Última lectura válida (la consulta session.c al iniciar). */
static struct k_spinlock last_lock;
static uint8_t last_pct = BATTERY_NO_DATA;
static float last_pack_v;
static int64_t last_ms;
static float min_pack_v = NAN;   /* mínima de la sesión (NAN = sin lectura); también bajo last_lock */

/* Lecturas seguidas bajo BATTERY_SHUTDOWN_PACK_V (confirmación del Apagado Seguro). Solo la tarea de batería
 * y battery_monitor_forget() (con VCC apagado, sin tarea midiendo). */
static uint8_t below_count;

void battery_monitor_forget(void)
{
	k_spinlock_key_t key = k_spin_lock(&last_lock);

	last_pct = BATTERY_NO_DATA;
	last_ms = 0;
	k_spin_unlock(&last_lock, key);
	below_count = 0;
}

float battery_monitor_min_pack_v(void)
{
	k_spinlock_key_t key = k_spin_lock(&last_lock);
	const float v = min_pack_v;

	k_spin_unlock(&last_lock, key);
	return v;
}

void battery_monitor_reset_min(void)
{
	k_spinlock_key_t key = k_spin_lock(&last_lock);

	min_pack_v = NAN;
	k_spin_unlock(&last_lock, key);
}

uint8_t battery_monitor_last_pct(uint32_t max_age_ms)
{
	k_spinlock_key_t key = k_spin_lock(&last_lock);
	const uint8_t pct = last_pct;
	const int64_t at = last_ms;

	k_spin_unlock(&last_lock, key);
	if (pct == BATTERY_NO_DATA || (k_uptime_get() - at) > (int64_t)max_age_ms) {
		return BATTERY_NO_DATA;
	}
	return pct;
}

float battery_monitor_last_pack_v(uint32_t max_age_ms)
{
	k_spinlock_key_t key = k_spin_lock(&last_lock);
	const uint8_t pct = last_pct;
	const float v = last_pack_v;
	const int64_t at = last_ms;

	k_spin_unlock(&last_lock, key);
	if (pct == BATTERY_NO_DATA || (k_uptime_get() - at) > (int64_t)max_age_ms) {
		return NAN;
	}
	return v;
}

/* ---- Lectura bajo demanda (battery_monitor_request_now) ---- */
static K_MUTEX_DEFINE(req_mutex);          /* un solo solicitante a la vez */
static K_SEM_DEFINE(req_done_sem, 0, 1);
static atomic_t req_pending;
static volatile int req_result;

/* Histéresis de la alarma 0x11: true entre el levantamiento (% <= umbral) y la limpieza
 * (% >= umbral + BATTERY_ALARM_HYST_PCT). Solo la toca la tarea de batería. */
static bool batt_alarm_latched;

/* Divisor encendido esperando que C1 se cargue (0 = apagado). Solo la tarea de batería. */
static int64_t settle_since_ms;

static void divider_off(void)
{
#if !defined(CONFIG_HOLTER_TEST_BATT_FIXED_100)
	gpio_pin_set_dt(&batt_en, 0);   /* divisor desconectado (y el VDD del ADS si la placa lo conmuta) */
#endif
	settle_since_ms = 0;
}

/* Una medición, en dos pasadas del árbitro I2C:
 *   1) enciende el divisor (P1.00) y pide que la vuelvan a llamar en BATTERY_SETTLE_MS (*meas_rc = -EINPROGRESS);
 *   2) cumplido el asentamiento, convierte, apaga el divisor y procesa la lectura.
 * Si la llaman antes de tiempo (un pedido bajo demanda adelanta la tarea) devuelve lo que falta.
 * *meas_rc = 0 si hubo lectura válida (ya actualizó telemetría, alarma y Apagado Seguro); -EINPROGRESS mientras
 * asienta; otro <0 si no hubo (-ESHUTDOWN sin VCC, -ERANGE implausible, o error del bus).
 * Retorno: el de las tareas del árbitro I2C (ver i2c_bus.h). */
static int battery_measure(int *meas_rc)
{
	*meas_rc = -EIO;

	if (!i2c_bus_is_powered()) {
		if (settle_since_ms != 0) {
			divider_off();   /* se cortó VCC mientras asentaba */
		}
		/* Sin VCC no hay medición ni error que informar. La sesión terminó o aún no inició:
		 * alarm_manager_reset() ya limpió las alarmas, así que se suelta el pestillo. */
		batt_alarm_latched = false;
		*meas_rc = -ESHUTDOWN;
		return BATTERY_SAMPLE_PERIOD_MS;
	}

	static uint8_t defer_count;
	static bool read_failing;

	/* 1) No medir con la bomba/válvula energizadas: el pack se hunde y una
	 *    lectura baja podría confirmar un Apagado Seguro (terminal) sin motivo. Una lectura
	 *    BAJO DEMANDA no difiere: quien la pide decide cuándo (p. ej. antes de inflar). Se mira al
	 *    encender el divisor y otra vez al convertir (un ciclo pudo arrancar durante el asentamiento). */
	if (!atomic_get(&req_pending) && actuators_active() &&
	    defer_count < BATTERY_DEFER_MAX_TRIES) {
		defer_count++;
		if (settle_since_ms != 0) {
			divider_off();
		}
		return BATTERY_DEFER_RETRY_MS;
	}

#if !defined(CONFIG_HOLTER_TEST_BATT_FIXED_100)
	/* 2) Asentamiento del divisor (ver BATTERY_SETTLE_MS): sin bloquear el bus. */
	if (settle_since_ms == 0) {
		gpio_pin_set_dt(&batt_en, 1);
		settle_since_ms = k_uptime_get();
		if (settle_since_ms == 0) {
			settle_since_ms = 1;
		}
		*meas_rc = -EINPROGRESS;
		return BATTERY_SETTLE_MS;
	}
	const int64_t settled_ms = k_uptime_get() - settle_since_ms;

	if (settled_ms < BATTERY_SETTLE_MS) {
		*meas_rc = -EINPROGRESS;
		return (int)(BATTERY_SETTLE_MS - settled_ms);
	}
#endif
	defer_count = 0;

#if defined(CONFIG_HOLTER_TEST_BATT_FIXED_100)
	/* PRUEBA (test_batt100.conf): batería fija en 100 %, sin tocar P1.00 ni el ADS1115. */
	const float raw_v = BATTERY_FULL_PACK_V;
	const float pack_v = BATTERY_FULL_PACK_V;
	const float adc_mv = BATTERY_FULL_PACK_V * 1000.0f / BATTERY_DIVIDER_RATIO;
	int rc = 0;
#else
	/* 3) Conversión (PWR-2: el divisor solo está encendido durante la medición). ads1115_read_mv()
	 *    reescribe la configuración del ADS en cada medición, así que no depende de estado previo. */
	float adc_mv = 0.0f;
	int rc = ads1115_read_mv(&adc_mv);

	divider_off();   /* siempre, también si la lectura falló */

	/* Tensión cruda del pack (divisor) y calibración de 2 puntos (ganancia y offset, VT-22). */
	const float raw_v = (adc_mv / 1000.0f) * BATTERY_DIVIDER_RATIO;
	const float pack_v = BATTERY_CAL_GAIN * raw_v + BATTERY_CAL_OFFSET_V;
#endif

	if (rc == 0 && (pack_v < BATTERY_PLAUSIBLE_MIN_V || pack_v > BATTERY_PLAUSIBLE_MAX_V)) {
		LOG_WRN("Lectura de batería implausible (%.2f V, crudo %.3f V, ADC %.0f mV): se ignora",
			(double)pack_v, (double)raw_v, (double)adc_mv);
		rc = -ERANGE;
	}

	if (rc != 0 && !i2c_bus_is_powered()) {
		*meas_rc = -ESHUTDOWN;
		return BATTERY_SAMPLE_PERIOD_MS;   /* se cortó VCC a mitad de la medición */
	}
	if (rc != 0) {
		*meas_rc = rc;
		below_count = 0;   /* una falla de medición no cuenta como "batería baja" */
		if (!read_failing) {
			read_failing = true;
			LOG_WRN("Lectura de batería no disponible (%s 0x%02X, rc=%d); "
				"reintento en %d s", BATTERY_ADC_MODEL, BATTERY_ADC_I2C_ADDR, rc,
				BATTERY_ERROR_RETRY_MS / 1000);
		}
		return BATTERY_ERROR_RETRY_MS;
	}
	if (read_failing) {
		read_failing = false;
		LOG_INF("Lectura de batería recuperada");
	}

	uint8_t pct = voltage_to_percent(pack_v);

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.battery_voltage_v = pack_v;
	g_telemetry.battery_pct = pct;
	k_mutex_unlock(&g_telemetry_mutex);

	k_spinlock_key_t key = k_spin_lock(&last_lock);

	last_pct = pct;
	last_pack_v = pack_v;
	last_ms = k_uptime_get();
	if (isnan(min_pack_v) || pack_v < min_pack_v) {
		min_pack_v = pack_v;
	}
	k_spin_unlock(&last_lock, key);

	/* Registro en la SD (no crítico: se agrupa). code = origen de la lectura. */
	const int16_t ev[3] = { sdf_scale_i16(pack_v, 100.0f), (int16_t)pct, 0 };

	(void)storage_put_event(SDF_EVT_BATTERY,
				atomic_get(&req_pending) ? SDF_BATT_ON_DEMAND : SDF_BATT_PERIODIC,
				rtc_time_now_unix(), ev, false);

	LOG_INF("Batería: %.2f V (%u %%) [crudo %.3f V]", (double)pack_v, pct, (double)raw_v);
	*meas_rc = 0;

	/* Alarma 0x11 con histéresis: se levanta con % <= umbral (configurable) y solo se limpia con
	 * % >= umbral + BATTERY_ALARM_HYST_PCT. Entre ambos valores conserva su estado. raise() es
	 * idempotente, así que se repite mientras esté enganchada. */
	const float thr = g_thresholds.batt_low_pct;

	if ((float)pct <= thr) {
		batt_alarm_latched = true;
	} else if ((float)pct >= thr + (float)BATTERY_ALARM_HYST_PCT) {
		batt_alarm_latched = false;
	}
	if (batt_alarm_latched) {
		alarm_manager_raise(ALM_BATERIA_BAJA);
	} else {
		alarm_manager_clear(ALM_BATERIA_BAJA);
	}

	/* 3) El Apagado Seguro es terminal: se exigen N lecturas consecutivas por DEBAJO de
	 *    BATTERY_SHUTDOWN_PACK_V (6.0 V, el 0 %). Con período de 10 min esperar al siguiente ciclo tardaría ~20-30
	 *    min (el BMS cortaría antes de cerrar la SD), así que las confirmaciones se
	 *    hacen con re-lecturas cada BATTERY_CONFIRM_INTERVAL_MS. */
	if (pack_v < BATTERY_SHUTDOWN_PACK_V) {
		if (++below_count >= BATTERY_SHUTDOWN_CONFIRM_N) {
			LOG_ERR("Batería crítica (%.2f V): forzando Apagado Seguro (PWR-6)",
				(double)pack_v);
			state_machine_on_low_battery();
			below_count = 0;
			return 0;
		}
		return BATTERY_CONFIRM_INTERVAL_MS;
	}

	below_count = 0;
	return 0;
}

/* Tarea periódica del árbitro I2C: mide y, si alguien pidió una lectura bajo demanda, le avisa. */
static int battery_task(void *ctx)
{
	ARG_UNUSED(ctx);

	int meas_rc;
	const int ret = battery_measure(&meas_rc);

	if (meas_rc == -EINPROGRESS) {
		return ret;   /* asentando el divisor: el pedido bajo demanda sigue esperando */
	}
	if (atomic_cas(&req_pending, 1, 0)) {
		req_result = meas_rc;
		k_sem_give(&req_done_sem);
	}
	return ret;
}

int battery_monitor_request_now(k_timeout_t timeout)
{
	const k_timepoint_t deadline = sys_timepoint_calc(timeout);

	if (!i2c_bus_is_powered()) {
		return -ESHUTDOWN;
	}
	if (k_mutex_lock(&req_mutex, timeout) != 0) {
		return -EBUSY;
	}

	k_sem_reset(&req_done_sem);
	atomic_set(&req_pending, 1);
	i2c_bus_kick_task("battery", 0);

	int rc = k_sem_take(&req_done_sem, sys_timepoint_timeout(deadline));

	if (rc == 0) {
		rc = req_result;
	} else {
		(void)atomic_set(&req_pending, 0);
		rc = -ETIMEDOUT;
	}
	k_mutex_unlock(&req_mutex);
	return rc;
}

void battery_monitor_init(void)
{
	if (!gpio_is_ready_dt(&batt_en)) {
		LOG_ERR("GPIO de alimentación del ADC (P1.00) no disponible; sin medición de batería");
		return;
	}

	gpio_pin_configure_dt(&batt_en, GPIO_OUTPUT_INACTIVE);
	settle_since_ms = 0;

	if (BATTERY_CAL_GAIN < 0.9f || BATTERY_CAL_GAIN > 1.1f ||
	    BATTERY_CAL_OFFSET_V < -0.5f || BATTERY_CAL_OFFSET_V > 0.5f) {
		LOG_WRN("Calibración de batería fuera de lo esperable (ganancia %.4f, offset %.3f V): "
			"revisar BATTERY_CAL_* y el divisor", (double)BATTERY_CAL_GAIN,
			(double)BATTERY_CAL_OFFSET_V);
	}

	if (i2c_bus_register_task("battery", BATTERY_SAMPLE_PERIOD_MS,
				  BATTERY_SAMPLE_PERIOD_MS, battery_task, NULL) != 0) {
		LOG_ERR("No se pudo registrar la tarea de batería en el árbitro I2C");
		return;
	}

#if defined(CONFIG_HOLTER_TEST_BATT_FIXED_100)
	LOG_WRN("PRUEBA: batería FIJA en 100 %% (%.1f V), el ADS1115 no se lee (test_batt100.conf)",
		(double)BATTERY_FULL_PACK_V);
#endif
	LOG_INF("Monitor de batería: ADC externo %s (I2C 0x%02X), divisor %.3f, cal. ganancia %.4f "
		"offset %.3f V, asentamiento %d ms, una lectura al iniciar el monitoreo y luego cada %d s",
		BATTERY_ADC_MODEL, BATTERY_ADC_I2C_ADDR, (double)BATTERY_DIVIDER_RATIO,
		(double)BATTERY_CAL_GAIN, (double)BATTERY_CAL_OFFSET_V, BATTERY_SETTLE_MS,
		BATTERY_SAMPLE_PERIOD_MS / 1000);
}
