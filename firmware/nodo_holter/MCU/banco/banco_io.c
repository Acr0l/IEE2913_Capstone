#include "banco_io.h"
#include "banco_core.h"
#include "banco_param.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>

LOG_MODULE_REGISTER(banco_io, LOG_LEVEL_INF);

#define BTN_DEBOUNCE_MS 20

/* Bits de la configuración del pin que SW2 toma de los parámetros en vez del devicetree. */
#define SW2_FLAGS_MASK ((gpio_dt_flags_t)(GPIO_ACTIVE_LOW | GPIO_PULL_UP | GPIO_PULL_DOWN))

typedef struct {
	struct gpio_dt_spec      spec;
	struct gpio_callback     cb;
	struct k_work_delayable  hold;
	atomic_t                 presses;
	int64_t                  last_edge_ms;
	bool                     pressed;
	bool                     ready;
	const char              *name;
} btn_t;

static btn_t btns[2] = {
	{ .spec = GPIO_DT_SPEC_GET(DT_ALIAS(userbutton), gpios), .name = "SW1" },
	{ .spec = GPIO_DT_SPEC_GET(DT_ALIAS(patientbutton), gpios), .name = "SW2" },
};

#define SW2 (&btns[1])

static void hold_handler(struct k_work *work)
{
	struct k_work_delayable *d = k_work_delayable_from_work(work);
	btn_t *b = CONTAINER_OF(d, btn_t, hold);

	if (gpio_pin_get_dt(&b->spec) > 0 && banco_param_get_i(BANCO_P_PARO_LOCAL) != 0) {
		LOG_WRN("%s mantenido: PARO local", b->name);
		banco_core_paro_local();
	}
}

static void btn_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(pins);
	btn_t *b = CONTAINER_OF(cb, btn_t, cb);
	const bool now_pressed = gpio_pin_get_dt(&b->spec) > 0;
	const int64_t now = k_uptime_get();

	if (now_pressed == b->pressed) {
		return;
	}
	b->pressed = now_pressed;
	if (now_pressed) {
		if (now - b->last_edge_ms >= BTN_DEBOUNCE_MS) {
			atomic_inc(&b->presses);
		}
		k_work_reschedule(&b->hold, K_MSEC(banco_param_get_i(BANCO_P_PARO_LOCAL_MS)));
	} else {
		(void)k_work_cancel_delayable(&b->hold);
	}
	b->last_edge_ms = now;
	banco_core_status_dirty();
}

/* Resistencia interna y polaridad de SW2 según BANCO_P_SW2_PULL y BANCO_P_SW2_ACTIVO. */
static gpio_dt_flags_t sw2_param_flags(void)
{
	gpio_dt_flags_t f = 0;

	switch (banco_param_get_i(BANCO_P_SW2_PULL)) {
	case 1:
		f |= GPIO_PULL_UP;
		break;
	case 2:
		f |= GPIO_PULL_DOWN;
		break;
	default:
		break;
	}
	if (banco_param_get_i(BANCO_P_SW2_ACTIVO) == 0) {
		f |= GPIO_ACTIVE_LOW;
	}
	return f;
}

/* (Re)configura el pin como entrada con interrupción en ambos flancos y resincroniza el estado. Cancela un
 * PARO local pendiente: la pulsación que lo armó se leyó con la configuración anterior. */
static int btn_setup(btn_t *b)
{
	(void)gpio_pin_interrupt_configure_dt(&b->spec, GPIO_INT_DISABLE);
	(void)k_work_cancel_delayable(&b->hold);

	int err = gpio_pin_configure_dt(&b->spec, GPIO_INPUT);

	if (err == 0) {
		err = gpio_pin_interrupt_configure_dt(&b->spec, GPIO_INT_EDGE_BOTH);
	}
	b->pressed = gpio_pin_get_dt(&b->spec) > 0;
	b->last_edge_ms = k_uptime_get();
	return err;
}

static void sw2_log(void)
{
	static const char *const pull[] = { "sin resistencia interna", "pull-up interno", "pull-down interno" };
	const int32_t p = banco_param_get_i(BANCO_P_SW2_PULL);

	LOG_INF("SW2 (P1.02): %s, presionado = %s; ahora el pin está en %s (%s)",
		pull[(p >= 0 && p <= 2) ? p : 0],
		(SW2->spec.dt_flags & GPIO_ACTIVE_LOW) ? "0 V" : "3,3 V",
		(gpio_pin_get_raw(SW2->spec.port, SW2->spec.pin) > 0) ? "alto" : "bajo",
		SW2->pressed ? "presionado" : "suelto");
}

void banco_io_init(void)
{
	SW2->spec.dt_flags = (gpio_dt_flags_t)((SW2->spec.dt_flags & ~SW2_FLAGS_MASK) | sw2_param_flags());

	for (size_t i = 0; i < ARRAY_SIZE(btns); i++) {
		btn_t *b = &btns[i];

		k_work_init_delayable(&b->hold, hold_handler);
		if (!gpio_is_ready_dt(&b->spec)) {
			LOG_ERR("%s: GPIO no disponible", b->name);
			continue;
		}
		gpio_init_callback(&b->cb, btn_isr, BIT(b->spec.pin));
		if (gpio_add_callback(b->spec.port, &b->cb) != 0 || btn_setup(b) != 0) {
			LOG_ERR("%s: no se pudo configurar el botón", b->name);
			continue;
		}
		b->ready = true;
	}
	if (SW2->ready) {
		sw2_log();
	}
}

void banco_io_reapply(void)
{
	const gpio_dt_flags_t f = (gpio_dt_flags_t)((SW2->spec.dt_flags & ~SW2_FLAGS_MASK) | sw2_param_flags());

	if (!SW2->ready || f == SW2->spec.dt_flags) {
		return;
	}
	SW2->spec.dt_flags = f;
	if (btn_setup(SW2) != 0) {
		LOG_ERR("SW2: no se pudo reconfigurar el pin");
	}
	sw2_log();
	banco_core_status_dirty();
}

void banco_io_status(banco_wr_t *w)
{
	banco_io_t s = {
		.sw1 = (gpio_pin_get_dt(&btns[0].spec) > 0) ? 1U : 0U,
		.sw2 = (gpio_pin_get_dt(&btns[1].spec) > 0) ? 1U : 0U,
		.pulsos_sw1 = (uint16_t)atomic_get(&btns[0].presses),
		.pulsos_sw2 = (uint16_t)atomic_get(&btns[1].presses),
	};

	s.estado = (s.sw1 || s.sw2) ? BANCO_EST_ENCENDIDA : BANCO_EST_APAGADA;
	banco_enc_io(w, &s);
}
