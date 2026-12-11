#include "banco_alim.h"
#include "banco_act.h"
#include "vcc.h"
#include "i2c_bus.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/pm/device.h>
#include <zephyr/logging/log.h>
#include <errno.h>

LOG_MODULE_REGISTER(banco_alim, LOG_LEVEL_INF);

#define SD_SPI_NODE DT_NODELABEL(spi1)
static const struct device *const spi_dev = DEVICE_DT_GET(SD_SPI_NODE);
static const struct gpio_dt_spec sd_cs = GPIO_DT_SPEC_GET_BY_IDX(SD_SPI_NODE, cs_gpios, 0);
static const struct gpio_dt_spec batt_en = GPIO_DT_SPEC_GET(DT_ALIAS(battmeas), gpios);

static K_MUTEX_DEFINE(alim_lock);
static bool    div_on;
static int64_t vcc_t0_ms;
static bool    i2c_err;
static bool    spi_err;

/* SPI suspendido (pines en "sleep": desconectados) y CS desconectado, igual que storage_sd.c en Reposo. */
static int spi_power_down(void)
{
	int rc = 0;

	if (device_is_ready(spi_dev)) {
		rc = pm_device_action_run(spi_dev, PM_DEVICE_ACTION_SUSPEND);
		if (rc == -EALREADY) {
			rc = 0;
		}
	}
	if (gpio_is_ready_dt(&sd_cs)) {
		(void)gpio_pin_configure(sd_cs.port, sd_cs.pin, GPIO_DISCONNECTED);
	}
	return rc;
}

void banco_alim_init(void)
{
	if (gpio_is_ready_dt(&batt_en)) {
		(void)gpio_pin_configure_dt(&batt_en, GPIO_OUTPUT_INACTIVE);
	} else {
		LOG_ERR("GPIO del divisor de batería (P1.00) no disponible");
	}
	div_on = false;

	const int rc = spi_power_down();

	if (rc != 0) {
		LOG_WRN("spi1: no se pudo suspender al arrancar (rc=%d)", rc);
	}
}

int banco_alim_vcc(bool on)
{
	k_mutex_lock(&alim_lock, K_FOREVER);
	if (on) {
		if (!vcc_is_on()) {
			vcc_t0_ms = k_uptime_get();
		}
		vcc_on();
		k_mutex_unlock(&alim_lock);
		return 0;
	}

	/* Orden de corte de producción: nada debe quedar manejando pines hacia chips sin alimentación. */
	const int irc = i2c_bus_suspend();
	const int src = spi_power_down();

	i2c_err = (irc != 0 && irc != -EALREADY);
	spi_err = (src != 0);
	if (i2c_err) {
		LOG_WRN("Al cortar VCC: el bus I2C no se pudo suspender (rc=%d)", irc);
	}
	if (spi_err) {
		LOG_WRN("Al cortar VCC: el SPI de la microSD no se pudo suspender (rc=%d)", src);
	}
	vcc_off();
	k_mutex_unlock(&alim_lock);
	return 0;
}

bool banco_alim_vcc_is_on(void)
{
	return vcc_is_on();
}

int banco_alim_batt_div(bool on)
{
	if (!gpio_is_ready_dt(&batt_en)) {
		return -ENODEV;
	}
	k_mutex_lock(&alim_lock, K_FOREVER);
	const int rc = gpio_pin_set_dt(&batt_en, on ? 1 : 0);

	if (rc == 0) {
		div_on = on;
	}
	k_mutex_unlock(&alim_lock);
	LOG_INF("Divisor de batería (P1.00) %s", on ? "ENCENDIDO" : "apagado");
	return rc;
}

bool banco_alim_batt_div_is_on(void)
{
	return div_on;
}

void banco_alim_status(banco_wr_t *w)
{
	const uint32_t rail_ms = banco_act_rail_on_ms();

	k_mutex_lock(&alim_lock, K_FOREVER);
	banco_alim_t s = {
		.vcc = vcc_is_on() ? 1U : 0U,
		.div = div_on ? 1U : 0U,
		.riel = banco_act_rail_is_on() ? 1U : 0U,
		.riel_s = rail_ms / 1000U,
	};

	s.vcc_s = s.vcc ? (uint32_t)((k_uptime_get() - vcc_t0_ms) / 1000) : 0U;
	s.estado = (s.vcc || s.div || s.riel) ? BANCO_EST_ENCENDIDA : BANCO_EST_APAGADA;
	if (i2c_err) {
		s.ind |= BANCO_IND_ALIM_I2C_ERR;
	}
	if (spi_err) {
		s.ind |= BANCO_IND_ALIM_SPI_ERR;
	}
	k_mutex_unlock(&alim_lock);
	banco_enc_alim(w, &s);
}
