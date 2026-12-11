#include "test_instr.h"

#ifdef CONFIG_HOLTER_TEST

#include "test_instr_calc.h"
#include "app_config.h"
#include "sd_format.h"
#include "storage_sd.h"
#include "telemetry.h"
#include "rtc_time.h"

#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(test_instr, LOG_LEVEL_INF);

/* Lo que exige la medición de RAM (holter_test.conf los activa). Sin ellos la cifra sería inventada. */
#if !defined(CONFIG_THREAD_MONITOR) || !defined(CONFIG_THREAD_STACK_INFO) || !defined(CONFIG_INIT_STACKS)
#error "CONFIG_HOLTER_TEST requiere CONFIG_THREAD_MONITOR, CONFIG_THREAD_STACK_INFO y CONFIG_INIT_STACKS (holter_test.conf)"
#endif
#if !defined(CONFIG_SYS_HEAP_RUNTIME_STATS)
#error "CONFIG_HOLTER_TEST requiere CONFIG_SYS_HEAP_RUNTIME_STATS (holter_test.conf)"
#endif

/* ============================================================================
 *  Arquitectura (PROTOCOLO_VALIDACION.md §6 y §8):
 *    hilo SD ---- test_instr_sd_frame() (spinlock, O(1)) ----> ventana de latencia
 *    workqueue del sistema, cada TEST_INSTR_PERIOD_MS ----> evento code 0 (SD) y code 1 (RAM) a la SD
 *  Todo vía storage_put_event(): no bloquea y, sin sesión abierta, descarta (no hay dónde registrarlo).
 *  Se usa la workqueue del sistema (y no un hilo propio) para no sumar una pila más a la RAM que se mide.
 *  El recorrido de hilos es k_thread_foreach_unlocked: k_thread_foreach() lo haría con las interrupciones
 *  bloqueadas, y el controlador BLE no tolera esa espera.
 * ============================================================================ */

static struct k_spinlock lat_lock;
static ti_lat_window_t   lat_win;
static struct k_work_delayable tick_work;
static bool session_was_active;

void test_instr_sd_frame(uint8_t type, uint32_t lat_cyc)
{
	ARG_UNUSED(type);

	const uint32_t us = k_cyc_to_us_floor32(lat_cyc);
	k_spinlock_key_t key = k_spin_lock(&lat_lock);

	ti_lat_add(&lat_win, us);
	k_spin_unlock(&lat_lock, key);
}

/* ---- RAM ---- */
static uint32_t ram_static_bytes(void)
{
	/* NO __kernel_ram_end - __kernel_ram_start: __kernel_ram_end es el FIN FÍSICO de la RAM (incluiría la libre)
	 * y __kernel_ram_start es el inicio de .bss (excluiría .data). Ver PROTOCOLO_VALIDACION.md §3.1. */
	return (uint32_t)((uintptr_t)_image_ram_end - (uintptr_t)_image_ram_start);
}

K_KERNEL_STACK_ARRAY_DECLARE(z_interrupt_stacks, CONFIG_MP_MAX_NUM_CPUS, CONFIG_ISR_STACK_SIZE);

/* Bytes de la pila de interrupciones nunca usados (relleno 0xAA de CONFIG_INIT_STACKS). */
static uint32_t isr_stack_unused(void)
{
	const uint8_t *buf = K_KERNEL_STACK_BUFFER(z_interrupt_stacks[0]);
	const size_t sz = K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[0]);
	size_t n = 0;

	while (n < sz && buf[n] == 0xAA) {
		n++;
	}
	return (uint32_t)n;
}

typedef struct {
	uint32_t unused_sum;
	uint32_t unused_min;
} stack_scan_t;

static void stack_cb(const struct k_thread *t, void *user_data)
{
	stack_scan_t *s = user_data;
	size_t unused = 0;

	if (k_thread_stack_space_get(t, &unused) == 0) {
		s->unused_sum += (uint32_t)unused;
		if ((uint32_t)unused < s->unused_min) {
			s->unused_min = (uint32_t)unused;
		}
	}
}

#if (CONFIG_HEAP_MEM_POOL_SIZE > 0)
extern struct k_heap _system_heap;
#endif

static void heap_stats(uint32_t *total, uint32_t *max_alloc)
{
	*total = 0;
	*max_alloc = 0;
#if (CONFIG_HEAP_MEM_POOL_SIZE > 0)
	struct sys_memory_stats st;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &st) == 0) {
		*total = (uint32_t)(st.free_bytes + st.allocated_bytes);
		*max_alloc = (uint32_t)st.max_allocated_bytes;
	}
#endif
}

/* ---- Eventos ---- */
static void emit_marker(void)
{
	const int16_t v[3] = {
		ti_sat_i16(HOLTER_TEST_NIBP_PERIOD_S),
		TEST_INSTR_VERSION,
		ti_bytes_to_16b(ram_static_bytes()),
	};

	(void)storage_put_event(SDF_EVT_TEST, SDF_TEST_MARKER, rtc_time_now_unix(), v, false);
}

static void emit_window(void)
{
	ti_lat_window_t w;
	k_spinlock_key_t key = k_spin_lock(&lat_lock);

	w = lat_win;
	ti_lat_reset(&lat_win);
	k_spin_unlock(&lat_lock, key);

	int16_t v_sd[3];

	ti_lat_encode(&w, v_sd);

	stack_scan_t s = { .unused_sum = 0, .unused_min = UINT32_MAX };
	uint32_t h_total, h_max;

	k_thread_foreach_unlocked(stack_cb, &s);
	heap_stats(&h_total, &h_max);

	const uint32_t used = ti_ram_used(ram_static_bytes(), s.unused_sum, isr_stack_unused(), h_total, h_max);
	const int16_t v_ram[3] = {
		ti_bytes_to_16b(used),
		ti_sat_i16(h_max),
		ti_sat_i16((s.unused_min == UINT32_MAX) ? 0U : s.unused_min),
	};
	const uint32_t t = rtc_time_now_unix();

	(void)storage_put_event(SDF_EVT_TEST, SDF_TEST_SD, t, v_sd, false);
	(void)storage_put_event(SDF_EVT_TEST, SDF_TEST_RAM, t, v_ram, false);
}

static void tick_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	bool active;

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	active = g_telemetry.session_active;
	k_mutex_unlock(&g_telemetry_mutex);

	if (active && !session_was_active) {
		/* Sesión nueva: la ventana empieza limpia (lo escrito antes era de la sesión anterior o del encabezado). */
		k_spinlock_key_t key = k_spin_lock(&lat_lock);

		ti_lat_reset(&lat_win);
		k_spin_unlock(&lat_lock, key);
		emit_marker();
	} else if (active) {
		/* La marca va en CADA tick, no solo en el primero: session_active se enciende en session.c ANTES de
		 * storage_open() (entre medio se programa el RTC y se dibuja el OLED), y un tick que cae en ese intervalo
		 * vería storage_put_event() descartar la marca sin aviso. Sin marca el análisis rechazaría el .BIN entero.
		 * Cuesta un evento de 12 B cada 10 s. */
		emit_marker();
		emit_window();
	}
	session_was_active = active;
	(void)k_work_reschedule(&tick_work, K_MSEC(TEST_INSTR_PERIOD_MS));
}

void test_instr_init(void)
{
	k_work_init_delayable(&tick_work, tick_handler);
	(void)k_work_reschedule(&tick_work, K_MSEC(TEST_INSTR_PERIOD_MS));
	LOG_WRN("BUILD DE PRUEBA (CONFIG_HOLTER_TEST): presión cada %d s (sin reintentar lecturas inválidas), eventos de "
		"prueba cada %d s. NO usar con un paciente real.", HOLTER_TEST_NIBP_PERIOD_S, TEST_INSTR_PERIOD_MS / 1000);
}

#endif /* CONFIG_HOLTER_TEST */
