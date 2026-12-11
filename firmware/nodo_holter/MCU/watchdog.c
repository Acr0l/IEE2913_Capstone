#include "watchdog.h"
#include "app_config.h"
#include "state_machine.h"
#include "reset_diag.h"
#include "storage_sd.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(watchdog, LOG_LEVEL_INF);

/* wdt0 es el label estándar del periférico WDT en el devicetree del SoC nRF52840: el .dtsi de
 * Nordic ya lo trae con status "okay", así que ningún overlay del proyecto lo declara ni lo
 * modifica. */
static const struct device *const wdt_dev = DEVICE_DT_GET(DT_NODELABEL(wdt0));
static int wdt_channel_id = -1;

static volatile int64_t last_checkpoint_ms[WATCHDOG_CHECKPOINT_COUNT];
/* Hasta cuándo un checkpoint tiene permiso para no latir (operación lenta conocida, ver
 * watchdog_checkpoint_grace). 0 = sin permiso. */
static volatile int64_t grace_until_ms[WATCHDOG_CHECKPOINT_COUNT];
static struct k_spinlock checkpoint_lock;

#ifdef CONFIG_HOLTER_DIAG
static int32_t diag_max_gap_ms[WATCHDOG_CHECKPOINT_COUNT];   /* mayor intervalo entre latidos */
static int32_t diag_hw_max_gap_ms;                           /* mayor intervalo entre wdt_feed() */
static int64_t diag_last_hw_feed_ms;
#endif

/* Hilo de Supervisión: baja prioridad (Sección "Tareas", ítem 8) para que,
 * si el sistema está tan sobrecargado que ni este hilo logra correr, el
 * propio WDT de hardware expire por inanición del supervisor — un
 * comportamiento fail-safe deliberado. */
#define WATCHDOG_STACK_SIZE 1536   /* incluye una escritura NVS síncrona al marcar la causa del reinicio */
K_THREAD_STACK_DEFINE(watchdog_stack, WATCHDOG_STACK_SIZE);
static struct k_thread watchdog_tid;

/* ------------------------------------------------------------------------
 *  El hilo de Análisis (ecg_analysis.c) detiene por completo su
 *  temporizador de muestreo fuera de los estados de adquisición activa,
 *  como optimización de energía/determinismo (ver ecg_analysis.h:
 *  ecg_analysis_start/stop, llamado desde state_machine.c). Mientras el
 *  sistema está en Reposo/Falla/Apagado Seguro, ese hilo está
 *  intencionalmente inactivo, no colgado: exigirle un checkpoint reciente
 *  en ese caso sería un falso positivo que reiniciaría el equipo cada vez
 *  que simplemente no hay nada que muestrear. Por eso el checkpoint de
 *  Análisis solo se EXIGE mientras el sistema está adquiriendo. El de NIBP se exige únicamente si esa
 *  sección está activa (CONFIG_HOLTER_ENABLE_NIBP): es un hilo que corre siempre. El de
 *  Almacenamiento se exige siempre que la SD está activa (CONFIG_HOLTER_ENABLE_SD): el hilo da una
 *  vuelta cada <= 500 ms también en Reposo, y sus operaciones lentas conocidas (montaje, cierre,
 *  borrado) piden un plazo con watchdog_checkpoint_grace(). Un hilo SD colgado durante una sesión no
 *  reinicia el equipo (ver WATCHDOG_STORAGE_IDLE_STALE_MS).
 * ------------------------------------------------------------------------ */
static bool checkpoint_is_required(watchdog_checkpoint_t cp)
{
	if (cp == WATCHDOG_CHECKPOINT_ANALYSIS) {
		return state_machine_is_acquiring(state_machine_get());
	}

	if (cp == WATCHDOG_CHECKPOINT_NIBP) {
		/* Con la sección de presión desactivada no existe el hilo NIBP: no hay checkpoint que exigir. */
		return IS_ENABLED(CONFIG_HOLTER_ENABLE_NIBP);
	}

	if (cp == WATCHDOG_CHECKPOINT_STORAGE) {
		/* Sin SD (CONFIG_HOLTER_ENABLE_SD=n) no existe el hilo de almacenamiento. Con SD el hilo da una
		 * vuelta cada <= 500 ms también en Reposo, así que se vigila siempre; sus operaciones lentas
		 * conocidas (montaje, cierre, borrado) piden un plazo con watchdog_checkpoint_grace(). Qué se
		 * hace si se cuelga depende del estado: ver WATCHDOG_STORAGE_IDLE_STALE_MS abajo. */
		return IS_ENABLED(CONFIG_HOLTER_ENABLE_SD);
	}
	return true;
}

/* Hilo SD colgado (p. ej. una microSD que quedó "ocupada" para siempre por un cable o un contacto flojo:
 * el driver SPI de Zephyr espera esa condición sin plazo). Durante una sesión NO se reinicia el Holter:
 * un reinicio deja al paciente sin monitoreo (el equipo vuelve a Reposo y no reanuda solo), mientras que
 * el ECG, la presión, las alarmas y el BLE no dependen de la SD (le entregan datos sin esperar). Se avisa
 * con la alarma 0x17 y el bit de error de SD (storage_sd_on_hang) y se sigue alimentando el WDT. Fuera de
 * una sesión (sin paciente que monitorear) sí se deja expirar el WDT, pero con un plazo largo
 * (WATCHDOG_STORAGE_IDLE_STALE_MS, contado desde que terminó la adquisición) para que la secuencia de
 * parada termine antes: es la única forma de recuperar la SD para la próxima sesión. */
#define WATCHDOG_STORAGE_IDLE_STALE_MS 15000

static void watchdog_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* NO hay una espera inicial bloqueante acá a propósito: watchdog_init()
	 * ya inicializó last_checkpoint_ms[] a "ahora" justo antes de crear
	 * este hilo, así que la primera evaluación de abajo ya encuentra todos
	 * los checkpoints "frescos" sin necesidad de esperar. Esto es
	 * deliberado: el WDT de hardware ya está armado con un timeout de
	 * WATCHDOG_TIMEOUT_MS (2 s) desde wdt_setup(); una espera bloqueante
	 * mayor a ese timeout antes del primer wdt_feed() (como
	 * WATCHDOG_THREAD_STALE_MS = 3 s) reiniciaría el equipo en cada boot,
	 * antes de que este hilo llegue siquiera a su primera iteración. */
	bool storage_hang_reported = false;
	bool marked = false;                      /* se anotó una causa de reinicio que todavía no ocurrió */
	int64_t idle_since_ms = k_uptime_get();   /* desde cuándo el sistema NO adquiere */

	for (;;) {
		int64_t now = k_uptime_get();
		uint8_t stale_mask = 0U;

		/* Se evalúa qué checkpoints son exigibles ANTES de tomar el
		 * spinlock: checkpoint_is_required() consulta state_machine_get(),
		 * que toma un k_mutex, y un mutex nunca puede tomarse mientras
		 * se sostiene un spinlock (podría dormir). */
		bool required[WATCHDOG_CHECKPOINT_COUNT];
		const bool acquiring = state_machine_is_acquiring(state_machine_get());

		if (acquiring) {
			idle_since_ms = now;
		}
		for (int i = 0; i < WATCHDOG_CHECKPOINT_COUNT; i++) {
			required[i] = checkpoint_is_required((watchdog_checkpoint_t)i);
		}

		k_spinlock_key_t key = k_spin_lock(&checkpoint_lock);

		for (int i = 0; i < WATCHDOG_CHECKPOINT_COUNT; i++) {
			if (!required[i] || now <= grace_until_ms[i]) {
				continue; /* checkpoint intencionalmente inactivo o en una operación lenta conocida */
			}
			int64_t ref = last_checkpoint_ms[i];
			int64_t limit = WATCHDOG_THREAD_STALE_MS;

			if (i == WATCHDOG_CHECKPOINT_STORAGE && !acquiring) {
				ref = MAX(ref, idle_since_ms);
				limit = WATCHDOG_STORAGE_IDLE_STALE_MS;
			}
			if ((now - ref) > limit) {
				stale_mask |= (uint8_t)BIT(i);
			}
		}
		k_spin_unlock(&checkpoint_lock, key);

		if ((stale_mask & BIT(WATCHDOG_CHECKPOINT_STORAGE)) != 0U && acquiring) {
			stale_mask &= (uint8_t)~BIT(WATCHDOG_CHECKPOINT_STORAGE);
			if (!storage_hang_reported) {
				storage_hang_reported = true;
				LOG_ERR("Watchdog: el hilo SD no responde; el monitoreo sigue sin registro en la SD");
				storage_sd_on_hang();
			}
		} else if ((stale_mask & BIT(WATCHDOG_CHECKPOINT_STORAGE)) == 0U && acquiring) {
			/* Solo un latido real del hilo SD rearma el aviso (un plazo de gracia en curso no cuenta). */
			k_spinlock_key_t k2 = k_spin_lock(&checkpoint_lock);
			const bool fresh = (now - last_checkpoint_ms[WATCHDOG_CHECKPOINT_STORAGE]) <= WATCHDOG_THREAD_STALE_MS;

			k_spin_unlock(&checkpoint_lock, k2);
			if (fresh) {
				storage_hang_reported = false;
			}
		}

		const bool all_alive = (stale_mask == 0U);

		if (all_alive && marked) {
			/* El checkpoint volvió a latir antes de que expirara el WDT: no hubo reinicio, se borra la marca. */
			marked = false;
			reset_diag_clear_watchdog();
		}
		if (all_alive && wdt_channel_id >= 0) {
			wdt_feed(wdt_dev, wdt_channel_id);
#ifdef CONFIG_HOLTER_DIAG
			if (diag_last_hw_feed_ms != 0) {
				const int32_t g = (int32_t)(now - diag_last_hw_feed_ms);

				if (g > diag_hw_max_gap_ms) {
					diag_hw_max_gap_ms = g;
				}
			}
			diag_last_hw_feed_ms = now;
#endif
		} else if (!all_alive) {
			/* No se alimenta el WDT: el hardware forzará el reset en
			 * <= WATCHDOG_TIMEOUT_MS. No se intenta ningún reset por
			 * software acá para no enmascarar el fallo real. Se deja anotado QUÉ
			 * checkpoint venció (en GPREGRET2 y, de respaldo, en flash): el Nodo lo
			 * muestra como causa del reinicio (reset_diag.h). */
			reset_diag_mark_watchdog(stale_mask);
			marked = true;
			LOG_ERR("Watchdog: checkpoint(s) 0x%x sin actividad reciente; NO se alimenta el WDT, "
				"se espera reset por hardware", stale_mask);
		}

		k_sleep(K_MSEC(WATCHDOG_FEED_PERIOD_MS));
	}
}

void watchdog_feed_checkpoint(watchdog_checkpoint_t cp)
{
	if (cp >= WATCHDOG_CHECKPOINT_COUNT) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&checkpoint_lock);
	const int64_t now = k_uptime_get();

#ifdef CONFIG_HOLTER_DIAG
	const int32_t gap = (int32_t)(now - last_checkpoint_ms[cp]);

	if (gap > diag_max_gap_ms[cp]) {
		diag_max_gap_ms[cp] = gap;
	}
#endif
	last_checkpoint_ms[cp] = now;
	k_spin_unlock(&checkpoint_lock, key);
}

void watchdog_checkpoint_grace(watchdog_checkpoint_t cp, uint32_t max_ms)
{
	if (cp >= WATCHDOG_CHECKPOINT_COUNT) {
		return;
	}

	k_spinlock_key_t key = k_spin_lock(&checkpoint_lock);
	const int64_t now = k_uptime_get();

	last_checkpoint_ms[cp] = now;
	grace_until_ms[cp] = now + (int64_t)max_ms;
	k_spin_unlock(&checkpoint_lock, key);
}

#ifdef CONFIG_HOLTER_DIAG
int32_t watchdog_diag_take_min_margin_ms(watchdog_checkpoint_t cp)
{
	if (cp >= WATCHDOG_CHECKPOINT_COUNT) {
		return INT32_MAX;
	}

	const bool required = checkpoint_is_required(cp);   /* toma un mutex: fuera del spinlock */
	k_spinlock_key_t key = k_spin_lock(&checkpoint_lock);
	const int32_t gap = diag_max_gap_ms[cp];

	diag_max_gap_ms[cp] = 0;
	k_spin_unlock(&checkpoint_lock, key);
	return (!required || gap == 0) ? INT32_MAX : (int32_t)WATCHDOG_THREAD_STALE_MS - gap;
}

int32_t watchdog_diag_take_hw_margin_ms(void)
{
	if (wdt_channel_id < 0) {
		return INT32_MAX;
	}

	k_spinlock_key_t key = k_spin_lock(&checkpoint_lock);
	const int32_t gap = diag_hw_max_gap_ms;

	diag_hw_max_gap_ms = 0;
	k_spin_unlock(&checkpoint_lock, key);
	return (gap == 0) ? INT32_MAX : (int32_t)WATCHDOG_TIMEOUT_MS - gap;
}
#endif

void watchdog_init(void)
{
	if (!device_is_ready(wdt_dev)) {
		LOG_ERR("Dispositivo WDT no disponible; el sistema NO tendrá "
			"protección de watchdog de hardware");
		return;
	}

	struct wdt_timeout_cfg wdt_cfg = {
		.window.min = 0,
		.window.max = WATCHDOG_TIMEOUT_MS,
		.callback = NULL, /* sin callback: se deja que el WDT resetee directo */
		.flags = WDT_FLAG_RESET_SOC,
	};

	wdt_channel_id = wdt_install_timeout(wdt_dev, &wdt_cfg);
	if (wdt_channel_id < 0) {
		LOG_ERR("wdt_install_timeout fallo rc=%d", wdt_channel_id);
		return;
	}

	int rc = wdt_setup(wdt_dev, WDT_OPT_PAUSE_HALTED_BY_DBG);

	if (rc != 0) {
		LOG_ERR("wdt_setup fallo rc=%d", rc);
		wdt_channel_id = -1;
		return;
	}

	int64_t now = k_uptime_get();

	for (int i = 0; i < WATCHDOG_CHECKPOINT_COUNT; i++) {
		last_checkpoint_ms[i] = now;
	}

	k_thread_create(&watchdog_tid, watchdog_stack, WATCHDOG_STACK_SIZE,
			watchdog_thread, NULL, NULL, NULL,
			PRIO_WATCHDOG_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&watchdog_tid, "watchdog_super");

	LOG_INF("Watchdog inicializado: timeout=%d ms, %d checkpoints supervisados",
		WATCHDOG_TIMEOUT_MS, WATCHDOG_CHECKPOINT_COUNT);
}
