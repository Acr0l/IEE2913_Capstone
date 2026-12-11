#include "unused_pins.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(unused_pins, LOG_LEVEL_INF);

/* GPIO_DISCONNECTED (= 0: ni GPIO_INPUT ni GPIO_OUTPUT) hace que el driver del nRF52840
 * ejecute nrf_gpio_cfg_default(): dirección entrada, buffer de entrada DESCONECTADO,
 * sin pull-up/pull-down. El pin no lee ni maneja nada. */
#define GPIO_PORT_0  DEVICE_DT_GET(DT_NODELABEL(gpio0))
#define GPIO_PORT_1  DEVICE_DT_GET(DT_NODELABEL(gpio1))
#define PORT_DEV(p)  GPIO_PORT_##p

void unused_pins_init(void)
{
	unsigned int n = 0;
	unsigned int failed = 0;

#define DISCONNECT_PIN(port, pin)                                                       \
	do {                                                                            \
		const struct device *d = PORT_DEV(port);                                \
										\
		if (device_is_ready(d) &&                                               \
		    gpio_pin_configure(d, (pin), GPIO_DISCONNECTED) == 0) {             \
			n++;                                                            \
		} else {                                                                \
			failed++;                                                       \
			LOG_WRN("P%d.%02d: no se pudo desconectar", (port), (pin));     \
		}                                                                       \
	} while (0);

	UNUSED_PINS_LIST(DISCONNECT_PIN)

#undef DISCONNECT_PIN

	/* Salidas de la interfaz que ya no se usan (buzzer P1.04 y LED rojo P1.06): salida fija en BAJO, no
	 * desconectadas. Un pin flotante en la base del transistor del buzzer podría hacerlo conducir o zumbar;
	 * en bajo queda cortado (y el LED, apagado). Nadie más los toca después. */
	unsigned int low = 0;

#define HOLD_PIN_LOW(port, pin)                                                         \
	do {                                                                            \
		const struct device *d = PORT_DEV(port);                                \
											\
		if (device_is_ready(d) &&                                               \
		    gpio_pin_configure(d, (pin), GPIO_OUTPUT_LOW) == 0) {               \
			low++;                                                          \
		} else {                                                                \
			failed++;                                                       \
			LOG_WRN("P%d.%02d: no se pudo dejar en bajo", (port), (pin));   \
		}                                                                       \
	} while (0);

	INACTIVE_LOW_PINS_LIST(HOLD_PIN_LOW)

#undef HOLD_PIN_LOW

	LOG_INF("Pines sin uso/pendientes: %u desconectados, %u en bajo fijo, %u con error (ver UNUSED_PINS_LIST e "
		"INACTIVE_LOW_PINS_LIST)", n, low, failed);
}
