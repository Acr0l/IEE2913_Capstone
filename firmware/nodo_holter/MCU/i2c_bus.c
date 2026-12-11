#include "i2c_bus.h"
#include "app_config.h"

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/pm/device.h>
#include <string.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <errno.h>

LOG_MODULE_REGISTER(i2c_bus, LOG_LEVEL_INF);

#define HOLTER_I2C_NODE DT_NODELABEL(i2c0)
BUILD_ASSERT(DT_NODE_HAS_STATUS(HOLTER_I2C_NODE, okay),
	     "i2c0 debe estar habilitado en el overlay (OLED + RTC + ADS1115)");

static const struct device *const i2c_dev = DEVICE_DT_GET(HOLTER_I2C_NODE);

/* Definidos estáticamente (no requieren init en runtime): así ningún orden de
 * arranque puede dejar el mutex sin inicializar. */
static K_MUTEX_DEFINE(i2c_bus_mutex);
static K_SEM_DEFINE(i2c_bus_wake_sem, 0, 1);

/* Cantidad de accesos del OLED esperando o sosteniendo el bus. */
static atomic_t oled_pending;

/* false mientras VCC está apagado: ninguna transacción toca el bus. */
static volatile bool bus_powered;

/* ------------------------------------------------------------------------
 *  Acceso del OLED
 * ------------------------------------------------------------------------ */
int i2c_bus_oled_lock(k_timeout_t timeout)
{
	if (!bus_powered) {
		return -ESHUTDOWN;
	}

	atomic_inc(&oled_pending); /* de inmediato: RTC/ADC dejan de pedir el bus */

	int rc = k_mutex_lock(&i2c_bus_mutex, timeout);

	if (rc != 0) {
		atomic_dec(&oled_pending);
		return rc;
	}
	if (!bus_powered) {   /* se suspendió mientras se esperaba el mutex */
		k_mutex_unlock(&i2c_bus_mutex);
		atomic_dec(&oled_pending);
		return -ESHUTDOWN;
	}
	return 0;
}

void i2c_bus_oled_unlock(void)
{
	k_mutex_unlock(&i2c_bus_mutex);
	atomic_dec(&oled_pending);
}

/* ------------------------------------------------------------------------
 *  Acceso de baja prioridad (RTC, ADC): cede mientras el OLED lo necesite.
 * ------------------------------------------------------------------------ */
static int lock_low(void)
{
	if (!bus_powered) {
		return -ESHUTDOWN;
	}

	int64_t deadline = k_uptime_get() + I2C_BUS_LOW_LOCK_TIMEOUT_MS;

	while (atomic_get(&oled_pending) > 0) {
		if (k_uptime_get() >= deadline) {
			return -EBUSY;
		}
		k_msleep(1);
	}

	int64_t left = deadline - k_uptime_get();

	if (left < 1) {
		left = 1;
	}
	int rc = k_mutex_lock(&i2c_bus_mutex, K_MSEC(left));

	if (rc == 0 && !bus_powered) {
		k_mutex_unlock(&i2c_bus_mutex);
		return -ESHUTDOWN;
	}
	return rc;
}

int i2c_bus_write(uint16_t addr, const uint8_t *buf, size_t len)
{
	if (!device_is_ready(i2c_dev)) {
		return -ENODEV;
	}

	int rc = lock_low();

	if (rc != 0) {
		return rc;
	}
	rc = i2c_write(i2c_dev, buf, len, addr);
	k_mutex_unlock(&i2c_bus_mutex);
	return rc;
}

int i2c_bus_burst_read(uint16_t addr, uint8_t reg, uint8_t *buf, size_t len)
{
	if (!device_is_ready(i2c_dev)) {
		return -ENODEV;
	}

	int rc = lock_low();

	if (rc != 0) {
		return rc;
	}
	rc = i2c_burst_read(i2c_dev, addr, reg, buf, len);
	k_mutex_unlock(&i2c_bus_mutex);
	return rc;
}

/* ------------------------------------------------------------------------
 *  Planificador de tareas periódicas (RTC, ADC de batería)
 * ------------------------------------------------------------------------ */
struct i2c_task {
	const char   *name;
	uint32_t      period_ms;
	i2c_task_fn_t fn;
	void         *ctx;
	int64_t       next_due_ms;
	bool          used;
};

static struct i2c_task tasks[I2C_BUS_MAX_TASKS];
static struct k_spinlock tasks_lock;

#define I2C_SERVICE_STACK_SIZE 2048 /* RTC y batería; el Apagado Seguro solo se le pide al hilo de sesión */
K_THREAD_STACK_DEFINE(i2c_service_stack, I2C_SERVICE_STACK_SIZE);
static struct k_thread i2c_service_tid;
static bool service_started;

int i2c_bus_register_task(const char *name, uint32_t period_ms, uint32_t first_delay_ms,
			  i2c_task_fn_t fn, void *ctx)
{
	if (fn == NULL || period_ms == 0) {
		return -EINVAL;
	}

	int rc = -ENOMEM;
	k_spinlock_key_t key = k_spin_lock(&tasks_lock);

	for (int i = 0; i < I2C_BUS_MAX_TASKS; i++) {
		if (!tasks[i].used) {
			tasks[i] = (struct i2c_task){
				.name = name,
				.period_ms = period_ms,
				.fn = fn,
				.ctx = ctx,
				.next_due_ms = k_uptime_get() + first_delay_ms,
				.used = true,
			};
			rc = 0;
			break;
		}
	}
	k_spin_unlock(&tasks_lock, key);

	if (rc == 0) {
		LOG_INF("Tarea I2C '%s' registrada (período %u ms, primera en %u ms)",
			name, period_ms, first_delay_ms);
		k_sem_give(&i2c_bus_wake_sem); /* que el hilo recalcule su próximo despertar */
	} else {
		LOG_ERR("Sin cupo para la tarea I2C '%s' (I2C_BUS_MAX_TASKS=%d)",
			name, I2C_BUS_MAX_TASKS);
	}
	return rc;
}

/* ¿`a` debe correr antes que `b`? (ambas ya vencidas)
 *   1) la atrasada más de I2C_BUS_TASK_MAX_LATE_MS (anti-inanición),
 *   2) rate-monotonic: menor período primero,
 *   3) la que venció antes. */
static bool runs_before(const struct i2c_task *a, const struct i2c_task *b, int64_t now)
{
	bool a_late = (now - a->next_due_ms) > I2C_BUS_TASK_MAX_LATE_MS;
	bool b_late = (now - b->next_due_ms) > I2C_BUS_TASK_MAX_LATE_MS;

	if (a_late != b_late) {
		return a_late;
	}
	if (a->period_ms != b->period_ms) {
		return a->period_ms < b->period_ms;
	}
	return a->next_due_ms < b->next_due_ms;
}

static void i2c_service_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		if (!bus_powered) {
			(void)k_sem_take(&i2c_bus_wake_sem, K_FOREVER);   /* i2c_bus_resume() despierta */
			continue;
		}

		int64_t now = k_uptime_get();
		int64_t earliest = INT64_MAX;
		struct i2c_task *best = NULL;
		int due_count = 0;

		k_spinlock_key_t key = k_spin_lock(&tasks_lock);

		for (int i = 0; i < I2C_BUS_MAX_TASKS; i++) {
			struct i2c_task *t = &tasks[i];

			if (!t->used) {
				continue;
			}
			if (t->next_due_ms <= now) {
				due_count++;
				if (best == NULL || runs_before(t, best, now)) {
					best = t;
				}
			} else if (t->next_due_ms < earliest) {
				earliest = t->next_due_ms;
			}
		}
		k_spin_unlock(&tasks_lock, key);

		if (best == NULL) {
			k_timeout_t to = K_FOREVER;

			if (earliest != INT64_MAX) {
				to = K_MSEC((uint32_t)CLAMP(earliest - now, 1, 60000));
			}
			(void)k_sem_take(&i2c_bus_wake_sem, to);
			continue;
		}

		if (due_count > 1) {
			LOG_DBG("Coincidencia de %d tareas I2C: corre '%s' (menor período)",
				due_count, best->name);
		}

		int rc = best->fn(best->ctx);
		int64_t end = k_uptime_get();

		key = k_spin_lock(&tasks_lock);
		best->next_due_ms = end + ((rc > 0) ? (int64_t)rc : (int64_t)best->period_ms);
		k_spin_unlock(&tasks_lock, key);
	}
}

bool i2c_bus_is_powered(void)
{
	return bus_powered;
}

int i2c_bus_suspend(void)
{
	if (!bus_powered) {
		return 0;
	}

	bus_powered = false;   /* ninguna transacción nueva */

	/* Espera la transacción en curso (dura ~1 ms) y suspende el periférico con el bus tomado. */
	const int lrc = k_mutex_lock(&i2c_bus_mutex, K_MSEC(1000));
	const int rc = pm_device_action_run(i2c_dev, PM_DEVICE_ACTION_SUSPEND);

	if (lrc == 0) {
		k_mutex_unlock(&i2c_bus_mutex);
	}
	if (rc != 0 && rc != -EALREADY) {
		LOG_WRN("i2c0: no se pudo suspender (rc=%d)", rc);
	}
	LOG_INF("Bus I2C sin uso (VCC apagado)");
	return rc;
}

int i2c_bus_resume(void)
{
	if (bus_powered) {
		return 0;
	}

	const int rc = pm_device_action_run(i2c_dev, PM_DEVICE_ACTION_RESUME);

	if (rc != 0 && rc != -EALREADY) {
		LOG_ERR("i2c0: no se pudo reanudar (rc=%d)", rc);
		return rc;
	}

	const int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&tasks_lock);

	for (int i = 0; i < I2C_BUS_MAX_TASKS; i++) {
		if (tasks[i].used) {
			tasks[i].next_due_ms = now + tasks[i].period_ms;
		}
	}
	k_spin_unlock(&tasks_lock, key);

	bus_powered = true;
	k_sem_give(&i2c_bus_wake_sem);
	LOG_INF("Bus I2C activo");
	return 0;
}

void i2c_bus_kick_task(const char *name, uint32_t delay_ms)
{
	k_spinlock_key_t key = k_spin_lock(&tasks_lock);

	for (int i = 0; i < I2C_BUS_MAX_TASKS; i++) {
		if (tasks[i].used && tasks[i].name != NULL && strcmp(tasks[i].name, name) == 0) {
			tasks[i].next_due_ms = k_uptime_get() + delay_ms;
		}
	}
	k_spin_unlock(&tasks_lock, key);
	k_sem_give(&i2c_bus_wake_sem);
}

void i2c_bus_init(void)
{
	if (service_started) {
		return;
	}
	if (!device_is_ready(i2c_dev)) {
		LOG_ERR("i2c0 no disponible: RTC y ADC de batería quedarán inoperantes");
	}

	service_started = true;
	bus_powered = true;
	(void)i2c_bus_suspend();   /* al arrancar VCC está apagado */
	k_thread_create(&i2c_service_tid, i2c_service_stack, I2C_SERVICE_STACK_SIZE,
			i2c_service_thread, NULL, NULL, NULL,
			PRIO_I2C_SERVICE_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&i2c_service_tid, "i2c_service");

	LOG_INF("Árbitro I2C listo: OLED > RTC > ADC (rate-monotonic entre tareas periódicas), bus sin uso");
}
