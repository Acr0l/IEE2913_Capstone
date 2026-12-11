#include "banco_ui.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>
#include <errno.h>

LOG_MODULE_REGISTER(banco_ui, LOG_LEVEL_INF);

#define BUZZER_HZ_MIN  20U
#define BUZZER_HZ_MAX  20000U

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(alarmled), gpios);
static const struct pwm_dt_spec buzzer = PWM_DT_SPEC_GET(DT_ALIAS(buzzer0));

static K_MUTEX_DEFINE(ui_lock);
static bool     led_on;
static uint16_t bz_hz;
static int64_t  bz_end_ms;   /* 0 = continuo (o apagado si bz_hz = 0) */
static bool     pwm_err;

static int bz_apply_locked(uint16_t hz)
{
	if (!pwm_is_ready_dt(&buzzer)) {
		return -ENODEV;
	}
	int rc;

	if (hz == 0U) {
		/* Silencio: duty 0 con el periodo del devicetree (la salida queda en bajo). */
		rc = pwm_set_dt(&buzzer, buzzer.period, 0U);
	} else {
		const uint32_t period = (uint32_t)(1000000000ULL / hz);

		rc = pwm_set_dt(&buzzer, period, period / 2U);
	}
	pwm_err = (rc != 0);
	if (rc != 0) {
		LOG_WRN("Buzzer: el PWM rechazó %u Hz (rc=%d)", hz, rc);
	}
	return rc;
}

static void bz_stop_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	k_mutex_lock(&ui_lock, K_FOREVER);
	if (bz_end_ms != 0 && k_uptime_get() >= bz_end_ms) {
		bz_hz = 0U;
		bz_end_ms = 0;
		(void)bz_apply_locked(0U);
	}
	k_mutex_unlock(&ui_lock);
}

static K_WORK_DELAYABLE_DEFINE(bz_stop_work, bz_stop_handler);

void banco_ui_init(void)
{
	if (gpio_is_ready_dt(&led)) {
		(void)gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE);
	} else {
		LOG_ERR("GPIO del LED rojo (P1.06) no disponible");
	}
	k_mutex_lock(&ui_lock, K_FOREVER);
	bz_hz = 0U;
	bz_end_ms = 0;
	(void)bz_apply_locked(0U);
	k_mutex_unlock(&ui_lock);
}

int banco_ui_led(bool on)
{
	if (!gpio_is_ready_dt(&led)) {
		return -ENODEV;
	}
	const int rc = gpio_pin_set_dt(&led, on ? 1 : 0);

	if (rc == 0) {
		led_on = on;
		LOG_INF("LED rojo (P1.06) %s", on ? "ENCENDIDO" : "apagado");
	}
	return rc;
}

int banco_ui_buzzer(uint16_t hz, uint16_t ms)
{
	if (hz != 0U && (hz < BUZZER_HZ_MIN || hz > BUZZER_HZ_MAX)) {
		return -EINVAL;
	}
	k_mutex_lock(&ui_lock, K_FOREVER);
	(void)k_work_cancel_delayable(&bz_stop_work);
	const int rc = bz_apply_locked(hz);

	if (rc == 0) {
		bz_hz = hz;
		bz_end_ms = (hz != 0U && ms != 0U) ? k_uptime_get() + ms : 0;
		if (bz_end_ms != 0) {
			(void)k_work_schedule(&bz_stop_work, K_MSEC(ms));
		}
	}
	k_mutex_unlock(&ui_lock);
	if (rc == 0) {
		if (hz == 0U) {
			LOG_INF("Buzzer en silencio");
		} else if (ms == 0U) {
			LOG_INF("Buzzer a %u Hz (continuo)", hz);
		} else {
			LOG_INF("Buzzer a %u Hz por %u ms", hz, ms);
		}
	}
	return rc;
}

void banco_ui_quiet(void)
{
	k_mutex_lock(&ui_lock, K_FOREVER);
	(void)k_work_cancel_delayable(&bz_stop_work);
	if (bz_hz != 0U) {
		bz_hz = 0U;
		bz_end_ms = 0;
		(void)bz_apply_locked(0U);
	}
	k_mutex_unlock(&ui_lock);
}

void banco_ui_status(banco_wr_t *w)
{
	banco_ui_t s = { 0 };

	k_mutex_lock(&ui_lock, K_FOREVER);
	s.led = led_on ? 1U : 0U;
	s.buzzer_hz = bz_hz;
	if (bz_hz == 0U) {
		s.buzzer_ms = 0U;
	} else if (bz_end_ms == 0) {
		s.buzzer_ms = 0xFFFFU;
	} else {
		const int64_t left = bz_end_ms - k_uptime_get();

		s.buzzer_ms = (uint16_t)CLAMP(left, 0, 0xFFFE);
	}
	s.ind = pwm_err ? BANCO_IND_UI_PWM_ERR : 0U;
	k_mutex_unlock(&ui_lock);
	s.estado = (s.led || s.buzzer_hz) ? BANCO_EST_ENCENDIDA : BANCO_EST_APAGADA;
	banco_enc_ui(w, &s);
}
