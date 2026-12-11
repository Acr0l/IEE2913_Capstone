#include "rtc_time.h"
#include "i2c_bus.h"
#include "telemetry.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>

LOG_MODULE_REGISTER(rtc_time, LOG_LEVEL_INF);

/* Registros del DS3231 (0x00-0x06 hora/fecha en BCD, 0x0F estado). Se leen los
 * 16 registros 0x00..0x0F en UNA transacción (escritura de puntero + lectura
 * con repetición de START, atómica en el bus). */
#define DS3231_REG_START   0x00
#define DS3231_READ_LEN    16
#define DS3231_REG_STATUS  0x0F
#define DS3231_STATUS_OSF  0x80   /* oscilador se detuvo: la hora puede ser inválida */

/* Caché: rtc_time_now_unix() se llama una vez por buffer del SAADC (cada 200 ms) desde el
 * hilo de Análisis (prioridad 2). Nunca toca el bus: extrapola desde la última
 * hora programada o leída con el reloj del sistema (el DS3231 deriva ~2 ppm; k_uptime,
 * más, pero solo se re-ancla cada RTC_RESYNC_PERIOD_MS con el bus activo). */
static struct k_spinlock cache_lock;
static uint32_t cache_epoch;
static int64_t  cache_uptime_ms = -1;   /* < 0: todavía sin lectura válida del DS3231 */
static int64_t  boot_uptime_ms;

static bool read_failing;
static bool osf_warned;
static bool osf_active;               /* último valor leído de la bandera OSF */

/* Hora programada en esta sesión: ver rtc_time_program(). Lo protege cache_lock. */
static bool time_programmed;

/* Hay una hora recibida (en la caché, extrapolada con el reloj del sistema) que todavía no se pudo escribir y
 * verificar en el DS3231: la tarea periódica lo reintenta hasta lograrlo. Lo protege cache_lock. */
static bool program_pending;
static uint32_t program_retries;   /* reintentos fallidos de esta sesión (solo para no llenar el log) */

static int ds3231_write_epoch(uint32_t epoch);

static uint8_t rtc_bcd2bin(uint8_t v)
{
	return (uint8_t)(((v >> 4) * 10) + (v & 0x0F));
}

static int ds3231_read_epoch(uint32_t *out, bool *osf)
{
	uint8_t r[DS3231_READ_LEN];
	int rc = i2c_bus_burst_read(RTC_I2C_ADDR, DS3231_REG_START, r, sizeof(r));

	if (rc != 0) {
		return rc;
	}

	uint8_t sec = rtc_bcd2bin(r[0] & 0x7F);
	uint8_t min = rtc_bcd2bin(r[1] & 0x7F);
	uint8_t hour;

	if (r[2] & 0x40) {                       /* modo 12 h (no esperado): convertir */
		hour = (uint8_t)(rtc_bcd2bin(r[2] & 0x1F) % 12);
		if (r[2] & 0x20) {
			hour += 12;
		}
	} else {
		hour = rtc_bcd2bin(r[2] & 0x3F);
	}
	uint8_t mday = rtc_bcd2bin(r[4] & 0x3F);
	uint8_t mon  = rtc_bcd2bin(r[5] & 0x1F);     /* bit 7 = siglo, se ignora */
	uint8_t yr   = rtc_bcd2bin(r[6]);

	if (sec > 59 || min > 59 || hour > 23 || mday < 1 || mday > 31 ||
	    mon < 1 || mon > 12 || yr > 99) {
		return -EINVAL;                      /* bus con ruido / chip sin hora válida */
	}

	const rtc_datetime_t dt = {
		.year   = (uint16_t)(2000U + yr),
		.month  = mon,
		.day    = mday,
		.hour   = hour,
		.minute = min,
		.second = sec,
	};

	if (mday > rtc_days_in_month(dt.year, mon)) {
		return -EINVAL;                      /* p. ej. 31 de abril: hora no válida */
	}

	*out = rtc_datetime_to_epoch(&dt);
	*osf = (r[DS3231_REG_STATUS] & DS3231_STATUS_OSF) != 0;
	return 0;
}

/* Un intento de escribir en el DS3231 la hora actual de la caché y verificarla leyéndola de vuelta.
 * 0 si quedó escrita y coincide (sin OSF). Usa el bus: solo desde un hilo, con el bus activo. */
static int ds3231_program_once(void)
{
	int rc = ds3231_write_epoch(rtc_time_now_unix());

	if (rc != 0) {
		return rc;
	}

	uint32_t chip_epoch;
	bool osf = false;

	rc = ds3231_read_epoch(&chip_epoch, &osf);
	if (rc != 0) {
		return rc;
	}

	const int64_t diff = (int64_t)chip_epoch - (int64_t)rtc_time_now_unix();

	if (diff < -RTC_VERIFY_TOLERANCE_S || diff > RTC_VERIFY_TOLERANCE_S || osf) {
		LOG_WRN("DS3231: lo leído no coincide con lo escrito (dif=%d s, OSF=%d)", (int)diff, (int)osf);
		return -EIO;
	}
	return 0;
}

/* La hora no se pudo programar al iniciar: se reintenta en cada pasada de la tarea periódica (hilo de servicio
 * del bus I2C) hasta lograrlo. La sesión nunca espera por esto. */
static void rtc_retry_program(void)
{
	k_spinlock_key_t key = k_spin_lock(&cache_lock);
	const bool pending = program_pending && !time_programmed;

	k_spin_unlock(&cache_lock, key);
	if (!pending) {
		return;
	}

	const int rc = ds3231_program_once();

	key = k_spin_lock(&cache_lock);
	if (!program_pending) {
		/* La sesión terminó (rtc_time_invalidate) mientras se escribía: el resultado ya no vale. */
		k_spin_unlock(&cache_lock, key);
		return;
	}
	if (rc == 0) {
		time_programmed = true;
		program_pending = false;
		osf_active = false;
	}
	k_spin_unlock(&cache_lock, key);

	if (rc != 0) {
		if ((program_retries++ % 30U) == 0U) {   /* un aviso cada ~5 min, no uno cada 10 s */
			LOG_WRN("DS3231: sigue sin poder programarse (rc=%d); la sesión continúa y se reintenta cada %d s",
				rc, RTC_RESYNC_PERIOD_MS / 1000);
		}
		return;
	}

	/* Programado en un reintento: las tramas dejan de llevar «hora inválida» (ecg_analysis.c y el Nodo miran
	 * g_telemetry.time_programmed) y el planificador de presión pasa al calendario (rtc_time_programmed()). */
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.time_programmed = true;
	k_mutex_unlock(&g_telemetry_mutex);
	LOG_INF("DS3231 programado y verificado en un reintento (tras %u intentos fallidos)", (unsigned)program_retries);
}

/* Tarea periódica del árbitro I2C (registrada en rtc_time_init; no hay lectura inicial). */
static int rtc_sync_task(void *ctx)
{
	ARG_UNUSED(ctx);

	rtc_retry_program();   /* no hace nada si la hora ya está programada o no hay sesión */

	uint32_t epoch;
	bool osf = false;
	int rc = ds3231_read_epoch(&epoch, &osf);

	if (rc != 0) {
		if (!read_failing) {
			read_failing = true;
			LOG_WRN("DS3231 no responde (rc=%d): se extrapola con el reloj del "
				"sistema hasta que vuelva", rc);
		}
		return 0;
	}

	int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&cache_lock);

	/* Sin hora programada y verificada en esta sesión, lo que dice el chip no es confiable (sin pila,
	 * tras cortar VCC arranca en una fecha cualquiera con OSF activa): no debe pisar la caché. */
	if (time_programmed) {
		cache_epoch = epoch;
		cache_uptime_ms = now;
	}
	osf_active = osf;
	k_spin_unlock(&cache_lock, key);

	if (read_failing) {
		read_failing = false;
		LOG_INF("DS3231 recuperado");
	}
	if (osf && !osf_warned) {
		osf_warned = true;
		LOG_WRN("DS3231: bandera OSF activa (el oscilador se detuvo o la pila se "
			"agotó): la hora puede ser inválida hasta reprogramarla");
	}
	return 0;
}

void rtc_time_init(void)
{
	boot_uptime_ms = k_uptime_get();

	/* Sin lectura inicial: en Reposo el DS3231 no tiene alimentación. */
	i2c_bus_register_task("rtc", RTC_RESYNC_PERIOD_MS, RTC_RESYNC_PERIOD_MS,
			      rtc_sync_task, NULL);
	LOG_INF("RTC DS3231 (I2C 0x%02X): se programa al iniciar cada monitoreo", RTC_I2C_ADDR);
}

uint32_t rtc_time_now_unix(void)
{
	int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&cache_lock);
	int64_t at = cache_uptime_ms;
	uint32_t base = cache_epoch;

	k_spin_unlock(&cache_lock, key);

	if (at >= 0) {
		return base + (uint32_t)((now - at) / 1000);
	}
	/* Respaldo: preferible seguir adquiriendo con timestamps relativos al
	 * arranque que fallar toda la adquisición (p.ej. protoboard sin RTC). */
	return (uint32_t)((now - boot_uptime_ms) / 1000);
}

bool rtc_time_is_daytime(void)
{
	k_spinlock_key_t key = k_spin_lock(&cache_lock);
	int64_t at = cache_uptime_ms;

	k_spin_unlock(&cache_lock, key);

	if (at < 0) {
		/* Sin hora real: se asume día (período NIBP más frecuente) para no
		 * perder eventos durante bring-up sin el RTC. */
		return true;
	}

	/* La hora del DS3231 se guarda como "epoch ingenuo" (la hora local que muestra el chip
	 * convertida como si fuera UTC), así que la hora del día sale del módulo. */
	uint32_t epoch = rtc_time_now_unix();
	int hour = (int)((epoch / 3600U) % 24U);

	return (hour >= NIBP_DAY_START_HOUR) && (hour < NIBP_DAY_END_HOUR);
}

/* ============================================================================
 *  Programación de la hora al iniciar el monitoreo
 * ============================================================================ */
/* Escribe `epoch` (hora local "ingenua") en los registros 0x00..0x06 y limpia OSF. */
static int ds3231_write_epoch(uint32_t epoch)
{
	rtc_datetime_t dt;

	rtc_epoch_to_datetime(epoch, &dt);

	uint8_t buf[8] = {
		DS3231_REG_START,
		rtc_bin2bcd(dt.second),
		rtc_bin2bcd(dt.minute),
		rtc_bin2bcd(dt.hour),                 /* bit 6 = 0: formato de 24 h */
		rtc_day_of_week(epoch),
		rtc_bin2bcd(dt.day),
		rtc_bin2bcd(dt.month),                /* bit 7 (siglo) = 0 */
		rtc_bin2bcd((uint8_t)(dt.year - 2000U)),
	};
	int rc = i2c_bus_write(RTC_I2C_ADDR, buf, sizeof(buf));

	if (rc != 0) {
		return rc;
	}

	/* La hora ya es válida: se limpia OSF (bit 7 del registro de estado). */
	uint8_t st = 0;

	rc = i2c_bus_burst_read(RTC_I2C_ADDR, DS3231_REG_STATUS, &st, 1);
	if (rc == 0 && (st & DS3231_STATUS_OSF)) {
		uint8_t w[2] = { DS3231_REG_STATUS, (uint8_t)(st & ~DS3231_STATUS_OSF) };

		rc = i2c_bus_write(RTC_I2C_ADDR, w, sizeof(w));
	}
	return rc;
}

int rtc_time_program(const rtc_datetime_t *dt)
{
	if (dt == NULL || !rtc_datetime_valid(dt)) {
		return -EINVAL;
	}

	/* La caché toma la hora recibida de inmediato: los timestamps salen coherentes aunque el chip
	 * no responda. */
	const uint32_t recv_epoch = rtc_datetime_to_epoch(dt);
	const int64_t t0 = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&cache_lock);

	cache_epoch = recv_epoch;
	cache_uptime_ms = t0;
	time_programmed = false;
	program_pending = false;   /* la tarea periódica no reintenta mientras se programa acá */
	program_retries = 0;
	k_spin_unlock(&cache_lock, key);

	LOG_INF("Hora recibida: %04u-%02u-%02u %02u:%02u:%02u", dt->year, dt->month, dt->day,
		dt->hour, dt->minute, dt->second);

	int rc = -EIO;

	for (int attempt = 0; attempt < RTC_PROGRAM_RETRIES; attempt++) {
		if (attempt > 0) {
			k_msleep(RTC_PROGRAM_RETRY_MS);
		}

		/* Se escribe la hora extrapolada AL MOMENTO de escribir, no la recibida (así la demora de la
		 * espera de VCC y de los reintentos no atrasa el reloj), y se verifica leyéndola de vuelta. */
		rc = ds3231_program_once();
		if (rc == 0) {
			break;
		}
	}

	key = k_spin_lock(&cache_lock);
	time_programmed = (rc == 0);
	program_pending = (rc != 0);   /* la tarea periódica lo reintenta hasta lograrlo */
	osf_active = false;
	k_spin_unlock(&cache_lock, key);

	if (rc != 0) {
		LOG_ERR("DS3231: no se pudo programar la hora (rc=%d): la sesión sigue con la hora "
			"recibida, extrapolada con el reloj del sistema, y se reintenta cada %d s", rc,
			RTC_RESYNC_PERIOD_MS / 1000);
		return rc;
	}
	LOG_INF("DS3231 programado y verificado");
	return 0;
}

bool rtc_time_programmed(void)
{
	k_spinlock_key_t key = k_spin_lock(&cache_lock);
	const bool v = time_programmed;

	k_spin_unlock(&cache_lock, key);
	return v;
}

void rtc_time_invalidate(void)
{
	k_spinlock_key_t key = k_spin_lock(&cache_lock);

	time_programmed = false;
	program_pending = false;
	osf_active = false;
	k_spin_unlock(&cache_lock, key);
}

void rtc_time_get(rtc_datetime_t *dt)
{
	rtc_epoch_to_datetime(rtc_time_now_unix(), dt);
}

uint8_t rtc_time_status(void)
{
	k_spinlock_key_t key = k_spin_lock(&cache_lock);
	uint8_t st = 0;

	if (time_programmed) {
		st |= RTC_STATUS_PROGRAMMED;
	}
	if (cache_uptime_ms >= 0 && !read_failing) {
		st |= RTC_STATUS_DS3231_OK;
	}
	if (osf_active && !time_programmed) {
		st |= RTC_STATUS_OSF;
	}
	k_spin_unlock(&cache_lock, key);
	return st;
}
