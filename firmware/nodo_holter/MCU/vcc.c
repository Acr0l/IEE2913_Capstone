#include "vcc.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(vcc, LOG_LEVEL_INF);

static const struct gpio_dt_spec vcc_en = GPIO_DT_SPEC_GET(DT_ALIAS(vccen), gpios);
static volatile bool on;

void vcc_init(void)
{
	if (!gpio_is_ready_dt(&vcc_en)) {
		LOG_ERR("GPIO de VCC (P0.13) no disponible");
		return;
	}
	(void)gpio_pin_configure_dt(&vcc_en, GPIO_OUTPUT_INACTIVE);   /* VCC apagado */
	on = false;
}

void vcc_on(void)
{
	if (gpio_is_ready_dt(&vcc_en)) {
		(void)gpio_pin_set_dt(&vcc_en, 1);
	}
	on = true;
	LOG_INF("VCC encendido");
}

void vcc_off(void)
{
	if (gpio_is_ready_dt(&vcc_en)) {
		(void)gpio_pin_set_dt(&vcc_en, 0);
	}
	on = false;
	LOG_INF("VCC apagado");
}

bool vcc_is_on(void)
{
	return on;
}
