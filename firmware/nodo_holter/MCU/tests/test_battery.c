/* Monitor de batería (battery_monitor.c REAL) con el divisor de la PCB v2 simulado:
 *   P1.00 -> Q2/Q1 -> R13 200k / R14 100k -> nodo Batt con C1 = 100 nF (tau 6,7 ms) -> AIN0 del ADS.
 * El ADS simulado convierte la tensión del nodo en el instante en que se le pide la conversión.
 * Comprueba:
 *   - que con el asentamiento actual (BATTERY_SETTLE_MS) la lectura es la tensión real del pack, y cuánto
 *     leía el firmware anterior (5 ms: inicio cancelado por «batería crítica»);
 *   - que la espera NO bloquea el bus: la tarea devuelve el control al árbitro mientras asienta;
 *   - que un pedido bajo demanda solo se responde con la lectura asentada, aunque la tarea se adelante;
 *   - que el divisor se apaga si se corta VCC o si arrancan los actuadores durante el asentamiento.
 *   make -C tests batt */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

#include "app_config.h"

int stub_log_enabled;
int64_t stub_now_ms;
static inline int k_usleep(int32_t us) { stub_now_ms += us / 1000; return 0; }
#ifndef __maybe_unused
#define __maybe_unused __attribute__((unused))
#endif
typedef struct { int64_t at; } k_timepoint_t;
static inline k_timepoint_t sys_timepoint_calc(k_timeout_t t) { (void)t; return (k_timepoint_t){ 0 }; }
static inline k_timeout_t sys_timepoint_timeout(k_timepoint_t p) { (void)p; return K_NO_WAIT; }

/* ---- divisor + ADS simulados ---- */
#define TAU_MS     6.667
static double pack_v = 8.20;
static int    div_on;
static int64_t div_on_at;
static int    powered = 1;
static int    ads_reads;
static double conv_node_v;

int gpio_pin_set_dt(const struct gpio_dt_spec *s, int v)
{
	(void)s;
	if (v && !div_on) {
		div_on_at = stub_now_ms;
	}
	div_on = v;
	return 0;
}
int gpio_pin_get_dt(const struct gpio_dt_spec *s) { (void)s; return div_on; }
int gpio_pin_interrupt_configure_dt(const struct gpio_dt_spec *s, int f) { (void)s; (void)f; return 0; }

static double node_v(void)
{
	if (!div_on) {
		return 0.0;
	}
	/* La placa simulada es la que se calibró: su divisor real entrega (V_pack - OFFSET) / GANANCIA. */
	const double seen_v = (pack_v - (double)BATTERY_CAL_OFFSET_V) / (double)BATTERY_CAL_GAIN;

	return seen_v / (double)BATTERY_DIVIDER_RATIO * (1.0 - exp(-(double)(stub_now_ms - div_on_at) / TAU_MS));
}

bool i2c_bus_is_powered(void) { return powered; }
int i2c_bus_write(uint16_t addr, const uint8_t *w, size_t n)
{
	(void)addr;
	if (n == 3 && w[0] == 0x01 && (w[1] & 0x80)) {
		conv_node_v = node_v();   /* el ADS muestrea al iniciar la conversión */
		ads_reads++;
	}
	return 0;
}
int i2c_bus_burst_read(uint16_t addr, uint8_t reg, uint8_t *b, size_t n)
{
	(void)addr; (void)n;
	if (reg == 0x01) {
		b[0] = 0x80; b[1] = 0x00;   /* OS = 1: terminó */
	} else {
		int32_t raw = (int32_t)lround(conv_node_v * 1000.0 / 0.125);

		raw &= ~0xF;   /* ADS1015: 12 bit alineados a la izquierda */
		b[0] = (uint8_t)(raw >> 8); b[1] = (uint8_t)raw;
	}
	return 0;
}
int i2c_bus_register_task(const char *n, uint32_t p, uint32_t f, int (*fn)(void *), void *c)
{ (void)n; (void)p; (void)f; (void)fn; (void)c; return 0; }
void i2c_bus_kick_task(const char *n, uint32_t d) { (void)n; (void)d; }

/* ---- resto del sistema ---- */
#include "telemetry.h"
#include "nvs_thresholds.h"
telemetry_t g_telemetry;
struct k_mutex g_telemetry_mutex;
alarm_thresholds_t g_thresholds = { .batt_low_pct = 15.0f };
static int low_batt_shutdowns;
void alarm_manager_raise(uint8_t id) { (void)id; }
void alarm_manager_clear(uint8_t id) { (void)id; }
void state_machine_on_low_battery(void) { low_batt_shutdowns++; }
uint32_t rtc_time_now_unix(void) { return 0; }
int storage_put_event(uint8_t t, uint8_t c, uint32_t ts, const int16_t v[3], bool urg)
{ (void)t; (void)c; (void)ts; (void)v; (void)urg; return 0; }

#include "../battery_monitor.c"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("  FALLA: " __VA_ARGS__); printf("\n"); } \
			   else { printf("  ok: " __VA_ARGS__); printf("\n"); } } while (0)

/* El árbitro: corre la tarea, avanza el reloj lo que ella pida, hasta que termine una medición. */
static int run_until_done(int *meas_rc, int max_calls)
{
	int calls = 0, ret;

	do {
		ret = battery_measure(meas_rc);
		calls++;
		if (*meas_rc == -EINPROGRESS) {
			stub_now_ms += ret;
		}
	} while (*meas_rc == -EINPROGRESS && calls < max_calls);
	return calls;
}

int main(void)
{
	int rc, calls;

	stub_now_ms = 100000;
	battery_monitor_init();

	printf("lectura del firmware anterior (5 ms de espera)\n");
	{
		const double frac = 1.0 - exp(-5.0 / TAU_MS);

		printf("  con 5 ms el nodo llega al %.0f %%: un pack de %.2f V se leía como %.2f V (%u %%)\n", 100 * frac,
		       pack_v, pack_v * frac, voltage_to_percent((float)(pack_v * frac)));
		CHECK(voltage_to_percent((float)(pack_v * frac)) <= 5,
		      "con el firmware de entonces eso cancelaba el inicio por «batería crítica» (<= %d %%); hoy la batería "
		      "no cancela el inicio", 5);
	}

	printf("medición periódica en dos pasadas (asentamiento %d ms)\n", BATTERY_SETTLE_MS);
	int ret = battery_measure(&rc);

	CHECK(rc == -EINPROGRESS && ret == BATTERY_SETTLE_MS && div_on && ads_reads == 0,
	      "1ª pasada: enciende el divisor y devuelve el bus %d ms sin convertir", ret);
	stub_now_ms += ret;
	ret = battery_measure(&rc);
	CHECK(rc == 0 && !div_on && ads_reads == 1, "2ª pasada: convierte y apaga el divisor");
	CHECK(fabsf(g_telemetry.battery_voltage_v - (float)pack_v) < 0.015f, "lectura %.3f V con el pack en %.2f V",
	      (double)g_telemetry.battery_voltage_v, pack_v);
	CHECK(g_telemetry.battery_pct >= 85, "carga %u %%", g_telemetry.battery_pct);

	printf("la tarea se adelanta durante el asentamiento (un pedido bajo demanda la despierta)\n");
	ads_reads = 0;
	ret = battery_measure(&rc);
	stub_now_ms += 100;
	ret = battery_measure(&rc);
	CHECK(rc == -EINPROGRESS && ret == BATTERY_SETTLE_MS - 100 && div_on && ads_reads == 0,
	      "a los 100 ms no convierte: pide %d ms más", ret);
	stub_now_ms += ret;
	ret = battery_measure(&rc);
	CHECK(rc == 0 && ads_reads == 1 && fabsf(g_telemetry.battery_voltage_v - (float)pack_v) < 0.015f,
	      "al cumplirse el asentamiento lee %.3f V", (double)g_telemetry.battery_voltage_v);

	printf("pedido bajo demanda (inicio del monitoreo / antes de un ciclo NIBP)\n");
	k_sem_reset(&req_done_sem);
	atomic_set(&req_pending, 1);
	ret = battery_task(NULL);
	CHECK(atomic_get(&req_pending) == 1 && req_done_sem.count == 0, "mientras asienta el pedido sigue esperando");
	stub_now_ms += ret;
	ret = battery_task(NULL);
	CHECK(atomic_get(&req_pending) == 0 && req_done_sem.count == 1 && req_result == 0,
	      "se responde recién con la lectura asentada (rc=%d)", req_result);
	CHECK(BATTERY_SETTLE_MS + BATTERY_ADS_FIRST_WAIT_MS + BATTERY_ADS_POLL_MS * BATTERY_ADS_POLL_MAX + 1000 <=
	      START_BATT_REQUEST_TIMEOUT_MS && START_BATT_REQUEST_TIMEOUT_MS <= NIBP_BATT_REQUEST_TIMEOUT_MS,
	      "los plazos del inicio (%d ms) y del ciclo NIBP (%d ms) cubren la lectura con 1 s de margen",
	      START_BATT_REQUEST_TIMEOUT_MS, NIBP_BATT_REQUEST_TIMEOUT_MS);

	printf("cortes durante el asentamiento\n");
	ret = battery_measure(&rc);
	powered = 0;
	ret = battery_measure(&rc);
	CHECK(rc == -ESHUTDOWN && !div_on, "sin VCC: apaga el divisor y no mide");
	powered = 1;
	ads_reads = 0;
	ret = battery_measure(&rc);
	g_telemetry.pump_status = 1;
	stub_now_ms += ret;
	ret = battery_measure(&rc);
	CHECK(ret == BATTERY_DEFER_RETRY_MS && !div_on && ads_reads == 0,
	      "la bomba arrancó mientras asentaba: apaga el divisor y difiere %d ms", ret);
	g_telemetry.pump_status = 0;
	calls = run_until_done(&rc, 5);
	CHECK(rc == 0 && calls == 2, "con la bomba parada vuelve a medir en dos pasadas");

	printf("batería baja de verdad sigue disparando el Apagado Seguro\n");
	pack_v = 5.8;
	for (int i = 0; i < BATTERY_SHUTDOWN_CONFIRM_N; i++) {
		run_until_done(&rc, 5);
	}
	CHECK(low_batt_shutdowns == 1, "%d lecturas bajo %.1f V: Apagado Seguro", BATTERY_SHUTDOWN_CONFIRM_N,
	      (double)BATTERY_SHUTDOWN_PACK_V);

	printf(g_fail ? "test_battery: %d FALLAS\n" : "test_battery: OK%.0d\n", g_fail);
	return g_fail ? 1 : 0;
}
