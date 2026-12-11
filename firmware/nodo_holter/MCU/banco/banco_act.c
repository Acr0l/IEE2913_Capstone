#include "banco_act.h"
#include "banco_param.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>
#include <hal/nrf_gpio.h>
#include <errno.h>

LOG_MODULE_REGISTER(banco_act, LOG_LEVEL_INF);

static const struct gpio_dt_spec rail_en = GPIO_DT_SPEC_GET(DT_ALIAS(nibp_rail_en), gpios);
static const struct device *const pump_dev = DEVICE_DT_GET(DT_NODELABEL(pwm0));
static const struct device *const valve_dev = DEVICE_DT_GET(DT_NODELABEL(pwm2));

static K_MUTEX_DEFINE(act_lock);
static uint16_t pump_x10;      /* duty de la bomba */
static uint16_t seal_x10;      /* % sellado de la válvula */
static bool     rail_on;
static int64_t  rail_t0_ms;
static bool     pwm_err;
static int64_t  vent_end_ms;   /* fin de un vaciado en curso (0 = ninguno) */
static struct k_work_delayable vent_work;

/* ---- Utilidades (con act_lock tomado) ------------------------------------------------------------------- */
static bool valve_nc(void)
{
	return banco_param_get_i(BANCO_P_VALV_LOGICA) == 1;
}

static uint16_t valve_duty_locked(void)
{
	return valve_nc() ? (uint16_t)(1000U - seal_x10) : seal_x10;
}

/* duty_x10: fracción del periodo con el pulso activo; con polaridad invertida el pin está en BAJO durante el
 * pulso. Con duty 0 el driver deja el pin fijo en su nivel inactivo (según la polaridad). */
static int pwm_apply(const struct device *dev, float hz, bool inverted, uint16_t duty_x10)
{
	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	if (!(hz > 0.0f)) {
		return -EINVAL;
	}
	const uint32_t period_ns = (uint32_t)(1.0e9f / hz + 0.5f);
	const uint32_t pulse_ns = (uint32_t)(((uint64_t)period_ns * duty_x10) / 1000U);

	return pwm_set(dev, 0, period_ns, pulse_ns, inverted ? PWM_POLARITY_INVERTED : PWM_POLARITY_NORMAL);
}

static int apply_pump_locked(void)
{
	const int rc = pwm_apply(pump_dev, banco_param_get(BANCO_P_BOMBA_HZ),
				 banco_param_get_i(BANCO_P_BOMBA_POL) != 0, pump_x10);

	if (rc != 0) {
		LOG_WRN("Bomba: el driver PWM rechazó duty %u.%u %% (rc=%d)", pump_x10 / 10U, pump_x10 % 10U, rc);
	}
	return rc;
}

static int apply_valve_locked(void)
{
	const uint16_t duty = valve_duty_locked();
	const int rc = pwm_apply(valve_dev, banco_param_get(BANCO_P_VALV_HZ),
				 banco_param_get_i(BANCO_P_VALV_POL) != 0, duty);

	if (rc != 0) {
		LOG_WRN("Válvula: el driver PWM rechazó duty %u.%u %% (rc=%d)", duty / 10U, duty % 10U, rc);
	}
	return rc;
}

static void rail_set_locked(bool on)
{
	if (gpio_is_ready_dt(&rail_en)) {
		(void)gpio_pin_set_dt(&rail_en, on ? 1 : 0);
	}
	if (on && !rail_on) {
		rail_t0_ms = k_uptime_get();
	}
	rail_on = on;
}

/* Una orden manual toma el control: si había un vaciado programado, ya no corta el riel. */
static void cancel_vent_locked(void)
{
	if (vent_end_ms != 0) {
		vent_end_ms = 0;
		(void)k_work_cancel_delayable(&vent_work);
		LOG_INF("Vaciado cancelado por una orden manual");
	}
}

static void vent_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	k_mutex_lock(&act_lock, K_FOREVER);
	const bool due = (vent_end_ms != 0);

	if (due) {
		vent_end_ms = 0;
		rail_set_locked(false);
	}
	k_mutex_unlock(&act_lock);
	if (due) {
		LOG_INF("Vaciado terminado: riel apagado");
	}
}

/* ---- API ------------------------------------------------------------------------------------------------ */
void banco_act_init(void)
{
	/* Punto de partida: todo en bajo, antes que cualquier otro módulo (igual que nibp_hw_safe_init()). */
	if (gpio_is_ready_dt(&rail_en)) {
		(void)gpio_pin_configure_dt(&rail_en, GPIO_OUTPUT_INACTIVE);
	} else {
		LOG_ERR("GPIO del riel de actuadores (P0.09) no disponible");
	}
	nrf_gpio_cfg_output(NRF_GPIO_PIN_MAP(NIBP_PUMP_PIN_PORT, NIBP_PUMP_PIN_NUM));
	nrf_gpio_pin_clear(NRF_GPIO_PIN_MAP(NIBP_PUMP_PIN_PORT, NIBP_PUMP_PIN_NUM));
	/* Válvula en su nivel de ABIERTA (la placa invierte: NIBP_VALVE_PWM_INVERTED). */
	nrf_gpio_pin_write(NRF_GPIO_PIN_MAP(NIBP_VALVE_PIN_PORT, NIBP_VALVE_PIN_NUM), NIBP_VALVE_PWM_INVERTED ? 1U : 0U);
	nrf_gpio_cfg_output(NRF_GPIO_PIN_MAP(NIBP_VALVE_PIN_PORT, NIBP_VALVE_PIN_NUM));

	k_work_init_delayable(&vent_work, vent_handler);

	/* Sin banco_param_init() todavía los parámetros valen 0: se aplica con los valores de producción. */
	k_mutex_lock(&act_lock, K_FOREVER);
	pump_x10 = 0U;
	seal_x10 = 0U;
	rail_on = false;
	if (device_is_ready(pump_dev) && device_is_ready(valve_dev)) {
		(void)pwm_set(pump_dev, 0, 1000000000U / NIBP_PUMP_PWM_HZ, 0, PWM_POLARITY_NORMAL);
		(void)pwm_set(valve_dev, 0, 1000000000U / NIBP_VALVE_PWM_HZ, 0,
			      NIBP_VALVE_PWM_INVERTED ? PWM_POLARITY_INVERTED : PWM_POLARITY_NORMAL);
	} else {
		LOG_WRN("PWM0/PWM2 no disponibles (bomba y válvula quedan en bajo por GPIO)");
	}
	k_mutex_unlock(&act_lock);
}

int banco_act_rail(bool on)
{
	if (!gpio_is_ready_dt(&rail_en)) {
		return -ENODEV;
	}
	k_mutex_lock(&act_lock, K_FOREVER);
	cancel_vent_locked();
	rail_set_locked(on);
	k_mutex_unlock(&act_lock);
	LOG_INF("Riel de actuadores (P0.09) %s", on ? "ENCENDIDO" : "apagado");
	return 0;
}

bool banco_act_rail_is_on(void)
{
	return rail_on;
}

uint32_t banco_act_rail_on_ms(void)
{
	k_mutex_lock(&act_lock, K_FOREVER);
	const uint32_t ms = rail_on ? (uint32_t)(k_uptime_get() - rail_t0_ms) : 0U;

	k_mutex_unlock(&act_lock);
	return ms;
}

int banco_act_pump(uint16_t duty_x10)
{
	if (duty_x10 > 1000U) {
		return -EINVAL;
	}
	k_mutex_lock(&act_lock, K_FOREVER);
	cancel_vent_locked();
	pump_x10 = duty_x10;
	const int rc = apply_pump_locked();

	pwm_err = (rc != 0);
	k_mutex_unlock(&act_lock);
	return rc;
}

int banco_act_valve_seal(uint16_t seal)
{
	if (seal > 1000U) {
		return -EINVAL;
	}
	k_mutex_lock(&act_lock, K_FOREVER);
	cancel_vent_locked();
	seal_x10 = seal;
	const int rc = apply_valve_locked();

	pwm_err = (rc != 0);
	k_mutex_unlock(&act_lock);
	return rc;
}

int banco_act_valve_duty(uint16_t duty_x10)
{
	if (duty_x10 > 1000U) {
		return -EINVAL;
	}
	k_mutex_lock(&act_lock, K_FOREVER);
	cancel_vent_locked();
	seal_x10 = valve_nc() ? (uint16_t)(1000U - duty_x10) : duty_x10;
	const int rc = apply_valve_locked();

	pwm_err = (rc != 0);
	k_mutex_unlock(&act_lock);
	return rc;
}

void banco_act_zero(void)
{
	k_mutex_lock(&act_lock, K_FOREVER);
	cancel_vent_locked();
	pump_x10 = 0U;
	seal_x10 = 0U;
	const int rc1 = apply_pump_locked();
	const int rc2 = apply_valve_locked();

	pwm_err = (rc1 != 0 || rc2 != 0);
	k_mutex_unlock(&act_lock);
}

void banco_act_stop_pump(void)
{
	k_mutex_lock(&act_lock, K_FOREVER);
	pump_x10 = 0U;
	pwm_err = (apply_pump_locked() != 0);
	k_mutex_unlock(&act_lock);
}

void banco_act_vent(void)
{
	bool nc_without_rail = false;
	uint32_t vent_ms = 0U;

	k_mutex_lock(&act_lock, K_FOREVER);
	vent_end_ms = 0;
	(void)k_work_cancel_delayable(&vent_work);
	pump_x10 = 0U;
	seal_x10 = 0U;   /* abierta, según la lógica */
	const int rc1 = apply_pump_locked();
	const int rc2 = apply_valve_locked();

	pwm_err = (rc1 != 0 || rc2 != 0);
	if (!valve_nc()) {
		rail_set_locked(false);   /* NA: sin energía la válvula queda abierta */
	} else if (rail_on) {
		vent_ms = (uint32_t)banco_param_get_i(BANCO_P_VACIADO_MS);
		if (vent_ms == 0U) {
			rail_set_locked(false);
		} else {
			vent_end_ms = k_uptime_get() + vent_ms;
			k_work_reschedule(&vent_work, K_MSEC(vent_ms));
		}
	} else {
		nc_without_rail = true;
	}
	k_mutex_unlock(&act_lock);

	if (nc_without_rail) {
		LOG_WRN("Apagar y vaciar: válvula NC con el riel apagado, queda cerrada (el banco no enciende el riel solo)");
	} else if (vent_ms > 0U) {
		LOG_INF("Apagar y vaciar: bomba 0, válvula NC abierta %u ms y luego riel apagado", (unsigned)vent_ms);
	} else {
		LOG_INF("Apagar y vaciar: bomba 0, válvula abierta, riel apagado");
	}
}

void banco_act_reapply(void)
{
	k_mutex_lock(&act_lock, K_FOREVER);
	const int rc1 = apply_pump_locked();
	const int rc2 = apply_valve_locked();

	pwm_err = (rc1 != 0 || rc2 != 0);
	k_mutex_unlock(&act_lock);
}

bool banco_act_any_active(void)
{
	k_mutex_lock(&act_lock, K_FOREVER);
	const bool a = rail_on || pump_x10 > 0U || valve_duty_locked() > 0U;

	k_mutex_unlock(&act_lock);
	return a;
}

void banco_act_status(banco_wr_t *w)
{
	k_mutex_lock(&act_lock, K_FOREVER);
	banco_act_t s = {
		.bomba_x10 = pump_x10,
		.sello_x10 = seal_x10,
		.duty_valv_x10 = valve_duty_locked(),
		.logica = (uint8_t)banco_param_get_i(BANCO_P_VALV_LOGICA),
		.pol_bomba = (uint8_t)banco_param_get_i(BANCO_P_BOMBA_POL),
		.pol_valv = (uint8_t)banco_param_get_i(BANCO_P_VALV_POL),
		.hz_bomba = banco_param_get(BANCO_P_BOMBA_HZ),
		.hz_valv = banco_param_get(BANCO_P_VALV_HZ),
	};

	s.estado = (rail_on || s.bomba_x10 > 0U || s.duty_valv_x10 > 0U) ? BANCO_EST_ENCENDIDA : BANCO_EST_APAGADA;
	if ((s.bomba_x10 > 0U || s.duty_valv_x10 > 0U) && !rail_on) {
		s.ind |= BANCO_IND_ACT_SIN_RIEL;
	}
	if (pwm_err) {
		s.ind |= BANCO_IND_ACT_PWM_ERR;
	}
	if (vent_end_ms != 0) {
		const int64_t left = vent_end_ms - k_uptime_get();

		s.vaciado_ms = (left > 0) ? (uint32_t)left : 0U;
		s.ind |= BANCO_IND_ACT_VACIANDO;
	}
	k_mutex_unlock(&act_lock);
	banco_enc_act(w, &s);
}
