#include "lead_off.h"
#include "telemetry.h"
#include "alarm_manager.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(lead_off, LOG_LEVEL_INF);

#define LEAD_OFF_1_NODE DT_ALIAS(leadoff1)
#define LEAD_OFF_2_NODE DT_ALIAS(leadoff2)

static const struct gpio_dt_spec lead1 = GPIO_DT_SPEC_GET(LEAD_OFF_1_NODE, gpios);
static const struct gpio_dt_spec lead2 = GPIO_DT_SPEC_GET(LEAD_OFF_2_NODE, gpios);

static struct gpio_callback cb1, cb2;

/* ------------------------------------------------------------------------
 *  Workqueue dedicada, separada de la workqueue del sistema (que también
 *  atiende la pila de Bluetooth, NVS/settings, etc.). ECG-5 exige detectar
 *  un electrodo suelto en < 2 s; una workqueue propia a PRIO_LEAD_OFF_WORK
 *  evita que ese plazo dependa de cuánto trabajo tenga encolado la workqueue
 *  del sistema en un momento dado — el mismo criterio de determinismo que ya
 *  usa ui_oled.c para su propia workqueue (el botón físico vive allí).
 * ------------------------------------------------------------------------ */
#define LEAD_OFF_WORKQ_STACK_SIZE 768
K_THREAD_STACK_DEFINE(lead_off_workq_stack, LEAD_OFF_WORKQ_STACK_SIZE);
static struct k_work_q lead_off_workq;
static const struct k_work_queue_config lead_off_workq_cfg = {
	.name = "lead_off",
};

/* Debounce: en vez de bloquear la ISR, se agenda un work item retrasado
 * que vuelve a leer el pin tras LEAD_OFF_DEBOUNCE_MS. Si el estado sigue
 * siendo el mismo, se confirma el cambio; si no, se descarta como ruido. */
static struct k_work_delayable debounce_work;

static void debounce_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	int v1 = gpio_pin_get_dt(&lead1);
	int v2 = gpio_pin_get_dt(&lead2);
	uint8_t status = (v1 ? 0x01 : 0) | (v2 ? 0x02 : 0);

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.electrode_status = status;
	k_mutex_unlock(&g_telemetry_mutex);

	if (status != 0) {
		alarm_manager_raise(ALM_LEAD_OFF);
		LOG_WRN("Lead-off detectado: 0x%02x", status);
	} else {
		alarm_manager_clear(ALM_LEAD_OFF);
	}
}

static void lead_off_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	/* Reencola el debounce (no acumula duplicados gracias a K_NO_WAIT +
	 * reschedule implícito de k_work_delayable) sobre la workqueue
	 * dedicada, no la del sistema. */
	k_work_reschedule_for_queue(&lead_off_workq, &debounce_work,
				     K_MSEC(LEAD_OFF_DEBOUNCE_MS));
}

static bool inited;

void lead_off_init(void)
{
	if (!gpio_is_ready_dt(&lead1) || !gpio_is_ready_dt(&lead2)) {
		LOG_ERR("GPIO de lead-off no disponible");
		return;
	}

	k_work_queue_init(&lead_off_workq);
	k_work_queue_start(&lead_off_workq, lead_off_workq_stack,
			    LEAD_OFF_WORKQ_STACK_SIZE, PRIO_LEAD_OFF_WORK,
			    &lead_off_workq_cfg);

	k_work_init_delayable(&debounce_work, debounce_handler);

	gpio_init_callback(&cb1, lead_off_isr, BIT(lead1.pin));
	gpio_init_callback(&cb2, lead_off_isr, BIT(lead2.pin));
	gpio_add_callback(lead1.port, &cb1);
	gpio_add_callback(lead2.port, &cb2);
	inited = true;

	/* Reposo: no se lee el lead-off (el AD8232 sigue alimentado, pero los pines quedan desconectados). */
	lead_off_disable();

	LOG_INF("Lead-off inicializado (LO+ P1.13 / LO- P1.15), deshabilitado hasta iniciar el monitoreo");
}

void lead_off_enable(void)
{
	if (!inited) {
		return;
	}

	gpio_pin_configure_dt(&lead1, GPIO_INPUT);
	gpio_pin_configure_dt(&lead2, GPIO_INPUT);
	gpio_pin_interrupt_configure_dt(&lead1, GPIO_INT_EDGE_BOTH);
	gpio_pin_interrupt_configure_dt(&lead2, GPIO_INT_EDGE_BOTH);

	/* Estado inicial: si los electrodos ya estaban sueltos no ocurre ningún flanco y jamás se
	 * levantaría la alarma 0x10. */
	k_work_reschedule_for_queue(&lead_off_workq, &debounce_work, K_MSEC(LEAD_OFF_DEBOUNCE_MS));
}

void lead_off_disable(void)
{
	if (!inited) {
		return;
	}

	gpio_pin_interrupt_configure_dt(&lead1, GPIO_INT_DISABLE);
	gpio_pin_interrupt_configure_dt(&lead2, GPIO_INT_DISABLE);
	(void)k_work_cancel_delayable(&debounce_work);
	gpio_pin_configure(lead1.port, lead1.pin, GPIO_DISCONNECTED);
	gpio_pin_configure(lead2.port, lead2.pin, GPIO_DISCONNECTED);

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.electrode_status = 0;
	k_mutex_unlock(&g_telemetry_mutex);
	alarm_manager_clear(ALM_LEAD_OFF);
}

void lead_off_reevaluate(void)
{
	if (inited) {
		k_work_reschedule_for_queue(&lead_off_workq, &debounce_work,
					    K_MSEC(LEAD_OFF_DEBOUNCE_MS));
	}
}
