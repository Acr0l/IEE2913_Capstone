/* Ciclo de presión completo (nibp_control.c REAL) contra una manga simulada.
 *
 * nibp_control.c se incluye entero (como storage_sd.c en test_storage_sd.c) con el Zephyr simulado; la capa de
 * hardware (nibp_hw), el SAADC, la batería, las alarmas y la SD son dobles de prueba. La manga simulada responde a
 * los mandos de bomba y válvula y entrega DC (recta del sensor) y AC (oscilaciones con envolvente conocida).
 *
 * Comprueba la regla del ciclo:
 *   - una medición normal termina VÁLIDA con la recta por defecto (80 mV = 0 mmHg, 350 mV = 190 mmHg);
 *   - el cero medido se acepta valga lo que valga (300 mV, 20 mV): mismo resultado, ningún corte;
 *   - con la válvula abierta (la presión no sube) el ciclo se COMPLETA entero y recién al final informa la falla
 *     del sistema de actuación (alarma 0x14, evento, NIBP_RES_ACT_FAULT); el ciclo siguiente sano la retira;
 *   - sensor con saltos, congelado o saturado, fuga y vaciado lento: nada de eso corta el ciclo;
 *   - lo único que lo corta es la presión máxima (por software) y el corte por hardware (COMP);
 *   - la batería (sin lectura o baja) no impide medir;
 *   - los parámetros del Modo Técnico (recta, umbrales, polaridad, intervalo) se aplican.
 *   make -C tests cycle */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>

#include "app_config.h"

int stub_log_enabled;
int64_t stub_now_ms;

#include "telemetry.h"
#include "nvs_thresholds.h"
#include "nibp_hw.h"
#include "saadc_stream.h"
#include "sd_format.h"
#include "ble_gatt.h"
#include "watchdog.h"
#include "battery_monitor.h"
#include "alarm_manager.h"
#include "state_machine.h"
#include "rtc_time.h"
#include "storage_sd.h"

/* ------------------------------------------------------------------ sistema simulado */
telemetry_t g_telemetry;
struct k_mutex g_telemetry_mutex;
alarm_thresholds_t g_thresholds = { 120, 40, 180, 110, 90, 15 };
tech_params_t g_tech;

static void tech_defaults(void)
{
	g_tech = (tech_params_t){ NIBP_VALVE_PWM_INVERTED, 70, 65, NIBP_CAL_ZERO_MV, NIBP_CAL_SPAN_MV,
				  NIBP_CAL_SPAN_MMHG, NIBP_PERIOD_DAY_MIN };
}
float nvs_tech_mv_per_mmhg(void) { return (g_tech.cal_span_mv - g_tech.cal_zero_mv) / g_tech.cal_span_mmhg; }

static system_state_t sys_state = SYS_STATE_ECG_ACQUISITION;
system_state_t state_machine_get(void) { return sys_state; }
void state_machine_set(system_state_t s) { sys_state = s; }

static bool alarm_on[256];
static int alarm_raises[256];
void alarm_manager_raise(uint8_t c) { alarm_on[c] = true; alarm_raises[c]++; }
void alarm_manager_clear(uint8_t c) { alarm_on[c] = false; }
void alarm_manager_raise_src(uint8_t c, uint8_t s) { (void)s; alarm_manager_raise(c); }
void alarm_manager_clear_src(uint8_t c, uint8_t s) { (void)s; alarm_manager_clear(c); }

void ble_gatt_request_slow_telemetry(void) { }
uint32_t rtc_time_now_unix(void) { return (uint32_t)(stub_now_ms / 1000); }
bool rtc_time_programmed(void) { return false; }
void watchdog_feed_checkpoint(watchdog_checkpoint_t cp) { (void)cp; }
void watchdog_checkpoint_grace(watchdog_checkpoint_t cp, uint32_t ms) { (void)cp; (void)ms; }

static int   batt_rc;
static float batt_pack_v = 7.8f;
int battery_monitor_request_now(k_timeout_t t) { (void)t; return batt_rc; }
float battery_monitor_last_pack_v(uint32_t age) { (void)age; return batt_pack_v; }

/* Eventos hacia la SD: se cuentan por tipo y se guarda el último de cada uno. */
static int ev_count[32];
static int16_t ev_last[32][3];
static uint8_t ev_last_code[32];
int storage_put_event(uint8_t kind, uint8_t code, uint32_t t, const int16_t v[3], bool crit)
{
	(void)t; (void)crit;
	if (kind < 32) {
		ev_count[kind]++;
		ev_last_code[kind] = code;
		memcpy(ev_last[kind], v, sizeof(ev_last[kind]));
	}
	return 0;
}
int storage_put_pressure(uint32_t t, uint32_t i, const uint16_t *dc, const uint16_t *ac, uint8_t n)
{ (void)t; (void)i; (void)dc; (void)ac; (void)n; return 0; }
int storage_put_pressure_end(void) { return 0; }

/* ------------------------------------------------------------------ manga, bomba, válvula y sensor simulados */
static struct {
	/* estado físico */
	double p;            /* presión real de la manga, mmHg */
	bool   rail;
	int    pump_duty;    /* % */
	int    valve_seal;   /* % sellado */
	/* escenario */
	double zero_mv;      /* salida del sensor a 0 mmHg */
	double mv_per_mmhg;  /* sensibilidad REAL del sensor */
	bool   valve_stuck_open;   /* la válvula no sella: la presión no sube */
	bool   pump_runaway;       /* la bomba no obedece el corte: sigue inflando con el riel encendido */
	bool   sensor_jumps;       /* saltos de +-60 mmHg en la lectura cada 0,7 s */
	bool   freeze_3s;          /* la lectura queda idéntica 3 s en pleno desinflado */
	double leak_mmhg_s;        /* fuga constante con la válvula sellada */
	double pump_mmhg_s;        /* caudal de la bomba al 100 %, mmHg/s con la manga vacía */
	bool   no_samples_at_150;  /* el SAADC deja de entregar muestras al pasar 150 mmHg en el inflado */
	bool   adc_dc_stuck;       /* el SAADC entrega siempre el código del cero: el firmware no ve subir la presión,
	                            * pero la tensión REAL del pin (la que mira el comparador) sí sube */
	double map, w_hi, w_lo, amp;   /* envolvente oscilométrica (mmHg y cuentas ADC) */
	/* registro de lo que hizo el firmware */
	uint32_t idx;
	int    arms;
	uint32_t trip_mv, last_trip_req;
	bool   hw_cut_latched;     /* el comparador (simulado) cortó el riel */
	bool   comp_enabled;
	bool   comp_broken;        /* arm() devuelve error: sin corte por hardware */
	int    set_inverted_calls;
	bool   inverted;
	double peak_p;
	int    rail_on_fail;       /* nibp_hw_rail_on() falla */
	int64_t frozen_until;
	uint16_t frozen_dc, frozen_ac;
	int    samples_after_cut;
} sim;

static void sim_reset(void)
{
	memset(&sim, 0, sizeof(sim));
	sim.zero_mv = 80.0;
	sim.mv_per_mmhg = (350.0 - 80.0) / 190.0;
	sim.map = 95.0; sim.w_hi = 30.0; sim.w_lo = 22.0; sim.amp = 600.0;
	sim.pump_mmhg_s = 16.0;
	sim.inverted = (NIBP_VALVE_PWM_INVERTED != 0);
}

static double exp_sbp(void) { return sim.map + sim.w_hi * sqrt(2.0 * log(1.0 / 0.70)); }
static double exp_dbp(void) { return sim.map - sim.w_lo * sqrt(2.0 * log(1.0 / 0.65)); }

static void sim_actuators_dead(void) { sim.pump_duty = 0; sim.valve_seal = 0; }

/* Un paso de 20 ms de la física. */
static void sim_step(void)
{
	const double dt = 0.02;
	const bool pumping = sim.rail && (sim.pump_duty > 0 || sim.pump_runaway);
	const int duty = sim.pump_runaway ? 100 : sim.pump_duty;
	const double open = (!sim.rail || sim.valve_stuck_open) ? 1.0 : 1.0 - sim.valve_seal / 100.0;

	if (pumping) {
		sim.p += dt * sim.pump_mmhg_s * duty / 100.0 * (1.0 - sim.p / 600.0);
	}
	if (open >= 0.99) {
		sim.p -= dt * 12.0 * sim.p;                      /* válvula abierta: la manga se vacía en ~0,3 s */
	} else {
		sim.p -= dt * 0.527 * open * sqrt(fmax(sim.p, 0.0));   /* PWM de la válvula: caudal ~ apertura x raíz(P) */
		sim.p -= dt * sim.leak_mmhg_s;
	}
	if (sim.p < 0.0) {
		sim.p = 0.0;
	}
	if (sim.p > sim.peak_p) {
		sim.peak_p = sim.p;
	}
	/* Comparador analógico: corta el riel sin CPU al cruzar su tensión de disparo. */
	if (sim.comp_enabled && sim.rail && (sim.zero_mv + sim.p * sim.mv_per_mmhg) >= (double)sim.trip_mv) {
		sim.rail = false;
		sim.hw_cut_latched = true;
		sim_actuators_dead();
	}
}

/* ---- nibp_hw (doble de prueba) ---- */
void nibp_hw_safe_init(void) { }
int nibp_hw_rail_on(void)
{
	if (sim.rail_on_fail) {
		return -ENODEV;
	}
	sim.rail = true;
	return 0;
}
void nibp_hw_rail_off(void) { sim.rail = false; }
bool nibp_hw_rail_is_on(void) { return sim.rail; }
bool nibp_hw_pwm_ready(void) { return true; }
int nibp_hw_pump_set_duty(uint8_t d)
{
	if (d > 0 && !sim.rail) {
		return -EPERM;
	}
	sim.pump_duty = d;
	return 0;
}
int nibp_hw_pump_ramp_start(void) { return nibp_hw_pump_set_duty(NIBP_PUMP_RUN_DUTY_PCT); }
bool nibp_hw_pump_ramp_tick(void) { return false; }
uint8_t nibp_hw_pump_duty(void) { return (uint8_t)sim.pump_duty; }
int nibp_hw_valve_set_seal_pct(uint8_t s)
{
	if (s > 0 && !sim.rail) {
		return -EPERM;
	}
	sim.valve_seal = s;
	return 0;
}
uint8_t nibp_hw_valve_seal_pct(void) { return (uint8_t)sim.valve_seal; }
void nibp_hw_actuators_zero(void) { sim_actuators_dead(); }
int nibp_hw_valve_set_inverted(bool inv)
{
	if (sim.rail) {
		return -EBUSY;
	}
	sim.set_inverted_calls++;
	sim.inverted = inv;
	return 0;
}
bool nibp_hw_valve_inverted(void) { return sim.inverted; }
int nibp_hw_overpressure_arm(uint32_t trip_mv)
{
	sim.last_trip_req = trip_mv;
	if (sim.comp_broken || !sim.rail) {
		return -ENODEV;
	}
	/* Mismo redondeo que nibp_hw.c: primer escalón de 1200/64 mV en o sobre lo pedido. */
	sim.trip_mv = ((trip_mv * 64U + 1199U) / 1200U) * 1200U / 64U;
	sim.arms++;
	sim.comp_enabled = true;
	sim.hw_cut_latched = false;
	return 0;
}
uint32_t nibp_hw_overpressure_trip_mv(void) { return sim.trip_mv; }
void nibp_hw_overpressure_disarm(void) { sim.comp_enabled = false; sim.rail = false; }
bool nibp_hw_cut_pending(nibp_hw_cut_reason_t *r)
{
	if (sim.hw_cut_latched) {
		sim.hw_cut_latched = false;
		if (r != NULL) {
			*r = NIBP_HW_CUT_OVERPRESSURE;
		}
		return true;
	}
	return false;
}
void nibp_hw_cut(void) { sim.rail = false; sim_actuators_dead(); }

/* ---- SAADC (doble de prueba): una muestra de 50 Hz = un paso de la física ---- */
static bool nibp_channels;
int saadc_stream_set_nibp(bool on, uint32_t wait_ms) { (void)wait_ms; nibp_channels = on; return 0; }
int saadc_stream_read_nibp(saadc_nibp_sample_t *s, k_timeout_t timeout)
{
	if (sim.no_samples_at_150 && sim.p >= 150.0) {
		stub_now_ms += timeout.ms;
		sim.samples_after_cut++;
		sim_step();
		return -EAGAIN;
	}
	stub_now_ms += 20;
	sim_step();
	sim.idx += SAADC_NIBP_DECIMATION;

	const double t = (double)stub_now_ms / 1000.0;
	const double w = (sim.p >= sim.map) ? sim.w_hi : sim.w_lo;
	const double a = sim.amp * exp(-0.5 * pow((sim.p - sim.map) / w, 2.0));
	double p_read = sim.p;

	if (sim.sensor_jumps && (stub_now_ms % 700) < 20) {
		p_read += ((stub_now_ms / 700) % 2) ? 60.0 : -60.0;
	}
	if (sim.adc_dc_stuck) {
		p_read = 0.0;
	}
	double mv = sim.zero_mv + p_read * sim.mv_per_mmhg + 0.3 * sin(t * 911.0);   /* algo de ruido determinista */

	if (mv < 0.0) {
		mv = 0.0;
	}
	if (mv > 3300.0) {
		mv = 3300.0;
	}
	s->dc = (uint16_t)lround(mv / ADC_MV_PER_CODE);
	s->ac = (uint16_t)lround(8192.0 + 0.5 * a * sin(2.0 * M_PI * 1.2 * t));   /* 72 lpm */
	s->idx0 = sim.idx;

	if (sim.freeze_3s && sim.frozen_until == 0 && sys_state == SYS_STATE_NIBP_DEFLATE && sim.p < 130.0) {
		sim.frozen_until = stub_now_ms + 3000;
		sim.frozen_dc = s->dc;
		sim.frozen_ac = s->ac;
	}
	if (sim.frozen_until != 0 && stub_now_ms < sim.frozen_until) {
		s->dc = sim.frozen_dc;
		s->ac = sim.frozen_ac;
	}
	return 0;
}

#include "../nibp_control.c"

/* ------------------------------------------------------------------ pruebas */
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("  FALLA: " __VA_ARGS__); printf("\n"); } \
			   else { printf("  ok: " __VA_ARGS__); printf("\n"); } } while (0)

static void world_reset(void)
{
	sim_reset();
	tech_defaults();
	memset(alarm_on, 0, sizeof(alarm_on));
	memset(alarm_raises, 0, sizeof(alarm_raises));
	memset(ev_count, 0, sizeof(ev_count));
	memset(&stats, 0, sizeof(stats));
	batt_rc = 0;
	batt_pack_v = 7.8f;
	sys_state = SYS_STATE_ECG_ACQUISITION;
	next_target_mmhg = NIBP_INFLATE_FIRST_TARGET_MMHG;
	invalid_streak = 0;
	nibp_q_alarm = false;
	g_telemetry.sbp_mmhg = g_telemetry.dbp_mmhg = g_telemetry.map_mmhg = NAN;
	stub_now_ms += 600000;   /* otro ciclo, 10 min después */
}

/* Un intento completo, como lo hace el planificador: guardas + ciclo + resultado hacia el Nodo. */
static cycle_outcome_t run_slot(void)
{
	const int64_t t0 = stub_now_ms;

	sched.active = false;   /* sched_run solo publica; sin sesión planificada no arma reintentos */
	sched_run(NIBP_SCHED_RUN_SLOT);
	printf("    ciclo de %.1f s: resultado %u (motivo %u), PAS/PAD/PAM %.1f/%.1f/%.1f, manga máx %.1f mmHg\n",
	       (double)(stub_now_ms - t0) / 1000.0, g_telemetry.nibp_result, g_telemetry.nibp_reason,
	       (double)g_telemetry.sbp_mmhg, (double)g_telemetry.dbp_mmhg, (double)g_telemetry.map_mmhg, sim.peak_p);
	return cycle_outcome;
}

static bool readings_ok(double tol)
{
	return fabs(g_telemetry.sbp_mmhg - exp_sbp()) <= tol && fabs(g_telemetry.dbp_mmhg - exp_dbp()) <= tol &&
	       fabs(g_telemetry.map_mmhg - sim.map) <= tol;
}

int main(void)
{
	printf("recta por defecto: %.4f mV/mmHg (cero %d mV, %d mmHg en %d mV); presión máxima %.0f mmHg\n",
	       (double)NIBP_DC_MV_PER_MMHG, NIBP_CAL_ZERO_MV, NIBP_CAL_SPAN_MMHG, NIBP_CAL_SPAN_MV,
	       (double)NIBP_MAX_PRESSURE_MMHG);
	CHECK(fabsf(NIBP_DC_MV_PER_MMHG - 270.0f / 190.0f) < 1e-4f, "pendiente por defecto = (350 - 80) / 190 = 1,4211 mV/mmHg");

	printf("ciclo normal (cero en 80 mV)\n");
	world_reset();
	CHECK(run_slot() == CYCLE_VALID && g_telemetry.nibp_result == NIBP_RES_VALID, "lectura válida");
	CHECK(readings_ok(8.0), "PAS/PAD/PAM a +-8 mmHg de lo simulado (%.0f/%.0f/%.0f)", exp_sbp(), exp_dbp(), sim.map);
	CHECK(sim.peak_p > 170.0 && sim.peak_p < 195.0, "infló hasta el objetivo real de 180 mmHg (%.1f)", sim.peak_p);
	CHECK(!alarm_on[ALM_FALLA_ACTUADOR] && !alarm_on[ALM_SOBREPRESION] && !alarm_on[ALM_MANGA_PRESURIZADA],
	      "sin alarmas de presión");
	CHECK(ev_count[SDF_EVT_ABORT] == 0 && ev_count[SDF_EVT_FAULT] == 0, "sin cortes ni fallas en la SD");
	CHECK(sim.arms == 1 && sim.last_trip_req == (uint32_t)(80.0 + 280.0 * 270.0 / 190.0 + 0.5) + 0U,
	      "corte por hardware pedido en cero + 280 mmHg = %u mV (armado en %u mV)", sim.last_trip_req, sim.trip_mv);
	CHECK(!sim.rail && sim.pump_duty == 0 && sim.valve_seal == 0, "al terminar: riel apagado, bomba parada, válvula abierta");

	printf("el cero no importa: sensor con el cero en 300 mV\n");
	world_reset();
	sim.zero_mv = 300.0;
	CHECK(run_slot() == CYCLE_VALID && readings_ok(8.0), "lectura válida y con los mismos valores");
	CHECK(ev_count[SDF_EVT_ABORT] == 0 && !alarm_on[ALM_FALLA_ACTUADOR], "ningún corte ni alarma por el cero");
	CHECK(sim.last_trip_req > 690 && sim.last_trip_req < 705,
	      "el corte por hardware sigue al cero medido: %u mV (300 + 398)", sim.last_trip_req);
	CHECK(fabs(ev_last[SDF_EVT_SENSOR][1] / 10.0 - 300.0) < 2.0, "el cero medido (%.1f mV) queda en la SD",
	      ev_last[SDF_EVT_SENSOR][1] / 10.0);

	printf("el cero no importa: sensor con el cero en 20 mV (antes: «sensor desconectado»)\n");
	world_reset();
	sim.zero_mv = 20.0;
	CHECK(run_slot() == CYCLE_VALID && readings_ok(8.0), "lectura válida");

	printf("válvula abierta: la presión no sube\n");
	world_reset();
	sim.valve_stuck_open = true;
	{
		const int64_t t0 = stub_now_ms;
		const cycle_outcome_t out = run_slot();
		const double dur_s = (double)(stub_now_ms - t0) / 1000.0;

		CHECK(out == CYCLE_INVALID, "el ciclo se COMPLETA (termina sin lectura), no se corta");
		CHECK(dur_s > (NIBP_SENSOR_SETTLE_MS + NIBP_ZERO_MS + NIBP_INFLATE_TIMEOUT_MS) / 1000.0 - 1.0,
		      "recorre el auto-cero y todo el inflado sin que nada lo interrumpa (%.1f s)", dur_s);
		CHECK(ev_count[SDF_EVT_ABORT] == 0, "sin evento de corte");
		CHECK(alarm_on[ALM_FALLA_ACTUADOR] && alarm_raises[ALM_FALLA_ACTUADOR] == 1,
		      "AL TERMINAR: alarma 0x14, falla del sistema de actuación");
		CHECK(g_telemetry.nibp_result == NIBP_RES_ACT_FAULT, "resultado hacia el Nodo: NIBP_RES_ACT_FAULT");
		CHECK(ev_count[SDF_EVT_FAULT] == 1 && ev_last_code[SDF_EVT_FAULT] == NIBP_FAULT_PUMP_NO_ADVANCE,
		      "evento de falla en la SD (presión máxima %.2f mmHg)", ev_last[SDF_EVT_FAULT][0] / 100.0);
		CHECK(stats.faults[NIBP_FAULT_PUMP_NO_ADVANCE] == 1 && stats.aborted == 0, "contada en la trama de cierre");
		CHECK(invalid_streak == 0 && !alarm_on[ALM_MALA_CALIDAD], "no cuenta como mala calidad de señal");
	}
	printf("  ... y el ciclo siguiente, con la válvula sellando, retira la alarma\n");
	sim.valve_stuck_open = false;
	sim.peak_p = 0.0;
	stub_now_ms += 600000;
	CHECK(run_slot() == CYCLE_VALID && !alarm_on[ALM_FALLA_ACTUADOR], "lectura válida y 0x14 terminada");

	printf("no se puede encender el riel (error de mando): tampoco corta\n");
	world_reset();
	sim.rail_on_fail = 1;
	CHECK(run_slot() == CYCLE_INVALID && ev_count[SDF_EVT_ABORT] == 0 && alarm_on[ALM_FALLA_ACTUADOR] &&
	      g_telemetry.nibp_result == NIBP_RES_ACT_FAULT, "ciclo completo y falla de actuación informada al final");

	printf("lo que antes cortaba el ciclo ya no lo corta\n");
	world_reset();
	sim.sensor_jumps = true;
	(void)run_slot();
	CHECK(cycle_outcome != CYCLE_ABORTED && ev_count[SDF_EVT_ABORT] == 0 && !alarm_on[ALM_FALLA_ACTUADOR],
	      "sensor con saltos de 60 mmHg: ciclo completo, sin corte ni 0x14");
	world_reset();
	sim.freeze_3s = true;
	(void)run_slot();
	CHECK(cycle_outcome != CYCLE_ABORTED && ev_count[SDF_EVT_ABORT] == 0 && !alarm_on[ALM_FALLA_ACTUADOR],
	      "lectura congelada 3 s en el desinflado: ciclo completo, sin corte ni 0x14");
	world_reset();
	sim.leak_mmhg_s = 8.0;
	(void)run_slot();
	CHECK(cycle_outcome != CYCLE_ABORTED && ev_count[SDF_EVT_ABORT] == 0 && !alarm_on[ALM_FALLA_ACTUADOR],
	      "fuga de 8 mmHg/s (antes «fuga» y «válvula no regula»): ciclo completo, sin corte ni 0x14");
	world_reset();
	sim.zero_mv = 3250.0;   /* sensor casi saturado: el DC queda pegado al tope */
	(void)run_slot();
	CHECK(cycle_outcome != CYCLE_ABORTED && ev_count[SDF_EVT_ABORT] == 0,
	      "sensor saturado contra el riel: ciclo completo, sin corte (falla de actuación al final: %s)",
	      alarm_on[ALM_FALLA_ACTUADOR] ? "sí" : "no");

	printf("presión máxima: lo único que detiene la medición\n");
	world_reset();
	sim.pump_runaway = true;
	sim.comp_broken = true;   /* sin comparador: tiene que cortar el software */
	CHECK(run_slot() == CYCLE_ABORTED, "bomba que no obedece: ciclo cortado");
	CHECK(alarm_on[ALM_SOBREPRESION] && ev_count[SDF_EVT_ABORT] == 1 &&
	      ev_last_code[SDF_EVT_ABORT] == SDF_ABORT_OVERPRESSURE_SW, "corte por software, alarma 0x13");
	CHECK(sim.peak_p >= 279.0 && sim.peak_p < 284.0, "cortó en %.1f mmHg (máximo %.0f)", sim.peak_p,
	      (double)NIBP_MAX_PRESSURE_MMHG);
	CHECK(g_telemetry.nibp_result == NIBP_RES_ABORTED && g_telemetry.nibp_reason == SDF_ABORT_OVERPRESSURE_SW,
	      "resultado hacia el Nodo: cortada por presión máxima");
	CHECK(!alarm_on[ALM_FALLA_ACTUADOR] && !sim.rail, "sin 0x14; riel apagado");

	world_reset();
	sim.pump_runaway = true;
	sim.mv_per_mmhg = 2.0 * 270.0 / 190.0;   /* el sensor entrega el doble: el firmware «ve» el doble de presión */
	(void)run_slot();
	CHECK(cycle_outcome == CYCLE_ABORTED && alarm_on[ALM_SOBREPRESION], "corta por presión máxima según su lectura");

	world_reset();
	sim.pump_runaway = true;
	sim.zero_mv = 300.0;
	/* El comparador dispara en su escalón (>= lo pedido); el software, 2 muestras después de 280. Gana el primero. */
	(void)run_slot();
	CHECK(cycle_outcome == CYCLE_ABORTED && alarm_on[ALM_SOBREPRESION] && sim.peak_p < 295.0,
	      "con el cero en 300 mV la presión máxima sigue siendo ~280 mmHg reales (%.1f)", sim.peak_p);

	printf("corte por hardware (COMP) como respaldo: el firmware no ve subir la presión, pero sube\n");
	world_reset();
	sim.adc_dc_stuck = true;
	sim.pump_mmhg_s = 30.0;   /* bomba capaz de pasar el máximo dentro del tope de inflado */
	(void)run_slot();
	CHECK(cycle_outcome == CYCLE_ABORTED && alarm_on[ALM_SOBREPRESION] &&
	      ev_last_code[SDF_EVT_ABORT] == SDF_ABORT_OVERPRESSURE_HW, "el comparador corta el riel: ciclo cortado, alarma 0x13");
	CHECK(sim.peak_p >= 280.0 && sim.peak_p < 295.0, "cortó en %.1f mmHg reales (escalón del comparador sobre 280)", sim.peak_p);
	CHECK(!alarm_on[ALM_FALLA_ACTUADOR], "un ciclo cortado por presión máxima no informa falla de actuación");
	/* Mismo caso con una bomba que en los 20 s del tope de inflado no llega al máximo: no hay nada que corte. El
	 * ciclo se completa, la manga se libera al terminar el inflado y se informa la falla de actuación. */
	world_reset();
	sim.adc_dc_stuck = true;
	(void)run_slot();
	CHECK(cycle_outcome == CYCLE_INVALID && alarm_on[ALM_FALLA_ACTUADOR] && ev_count[SDF_EVT_ABORT] == 0,
	      "lectura de presión muerta y bomba normal: ciclo completo, falla de actuación al final (la manga llegó a "
	      "%.0f mmHg durante el tope de inflado de %d s)", sim.peak_p, NIBP_INFLATE_TIMEOUT_MS / 1000);

	printf("SAADC sin muestras: abre la válvula en vez de seguir a ciegas\n");
	world_reset();
	sim.no_samples_at_150 = true;
	CHECK(run_slot() == CYCLE_ABORTED && ev_last_code[SDF_EVT_ABORT] == SDF_ABORT_SENSING_FAULT,
	      "ciclo cortado por falta de muestras");
	CHECK(!alarm_on[ALM_FALLA_ACTUADOR] && !alarm_on[ALM_SOBREPRESION], "sin alarma de actuador ni de sobrepresión");
	CHECK(sim.peak_p < 175.0 && !sim.rail, "la bomba no siguió a ciegas (máx %.1f mmHg) y el riel quedó apagado", sim.peak_p);

	printf("la batería no impide medir\n");
	world_reset();
	batt_rc = -EIO;
	batt_pack_v = NAN;
	CHECK(run_slot() == CYCLE_VALID, "sin lectura de batería (ADC no responde): mide igual");
	CHECK(ev_count[SDF_EVT_CYCLE_SKIPPED] == 0, "ningún ciclo omitido");
	world_reset();
	batt_pack_v = 5.9f;
	CHECK(run_slot() == CYCLE_VALID && ev_count[SDF_EVT_CYCLE_SKIPPED] == 0, "pack en 5,9 V: mide igual");
	world_reset();
	sys_state = SYS_STATE_SAFE_SHUTDOWN;
	(void)run_slot();
	CHECK(g_telemetry.nibp_result == NIBP_RES_SKIPPED && sim.peak_p == 0.0 && ev_count[SDF_EVT_CYCLE_SKIPPED] == 1,
	      "en Apagado Seguro no hay medición (esa lógica no cambió)");

	printf("Modo Técnico: recta del sensor\n");
	world_reset();
	sim.mv_per_mmhg = 350.0 / 190.0;   /* otro sensor: 0 mV = 0 mmHg y 350 mV = 190 mmHg */
	sim.zero_mv = 0.5;
	g_tech.cal_zero_mv = 0;
	CHECK(run_slot() == CYCLE_VALID && readings_ok(8.0), "recta 0 mV / 350 mV / 190 mmHg aplicada: lectura correcta");
	CHECK(fabsf(mv_per_mmhg - 350.0f / 190.0f) < 1e-4f, "el ciclo usó %.4f mV/mmHg", (double)mv_per_mmhg);
	world_reset();
	sim.mv_per_mmhg = 8.3333;          /* sensor de la placa anterior */
	sim.zero_mv = 190.8;
	g_tech.cal_zero_mv = 191; g_tech.cal_span_mv = 1858; g_tech.cal_span_mmhg = 200;
	CHECK(run_slot() == CYCLE_VALID && readings_ok(8.0), "recta de 8,33 mV/mmHg aplicada: lectura correcta");

	printf("Modo Técnico: umbrales del método oscilométrico\n");
	world_reset();
	(void)run_slot();
	{
		const float sbp70 = g_telemetry.sbp_mmhg, dbp65 = g_telemetry.dbp_mmhg;

		world_reset();
		g_tech.sbp_ratio_pct = 50;
		g_tech.dbp_ratio_pct = 80;
		CHECK(run_slot() == CYCLE_VALID, "lectura válida con 50 %% / 80 %%");
		CHECK(g_telemetry.sbp_mmhg > sbp70 + 4.0f, "umbral sistólico 50 %%: PAS más alta (%.1f contra %.1f)",
		      (double)g_telemetry.sbp_mmhg, (double)sbp70);
		CHECK(g_telemetry.dbp_mmhg > dbp65 + 3.0f, "umbral diastólico 80 %%: PAD más alta (%.1f contra %.1f)",
		      (double)g_telemetry.dbp_mmhg, (double)dbp65);
		CHECK(fabsf(est_params.sbp_ratio - 0.50f) < 1e-6f && fabsf(est_params.dbp_ratio - 0.80f) < 1e-6f,
		      "el estimador recibió 0,50 y 0,80");
	}

	printf("Modo Técnico: polaridad de la válvula\n");
	world_reset();
	g_tech.valve_inverted = 0;
	(void)run_slot();
	CHECK(sim.set_inverted_calls >= 1 && sim.inverted == false, "polaridad normal aplicada antes de encender el riel");
	world_reset();
	g_tech.valve_inverted = 1;
	(void)run_slot();
	CHECK(sim.inverted == true, "polaridad invertida aplicada");

	printf("Modo Técnico: intervalo de presión de día\n");
	world_reset();
	sched_cfg.day_period_min = NIBP_PERIOD_DAY_MIN;
	CHECK(NIBP_PERIOD_DAY_MIN == 15 && sched_pol.unsynced_period_s == 900U, "por defecto 15 min (y 900 s sin hora en el RTC)");
	g_tech.nibp_period_min = 5;
	CHECK(sched_apply_period() && sched_cfg.day_period_min == 5 && sched_pol.unsynced_period_s == 300U,
	      "5 min: aplicado al calendario y al periodo fijo");
	CHECK(!sched_apply_period(), "sin cambios no rehace nada");
	g_tech.nibp_period_min = 7;
	CHECK(!sched_apply_period() && sched_cfg.day_period_min == 5, "7 min no divide a una hora: se ignora");
	g_tech.nibp_period_min = 60;
	CHECK(sched_apply_period() && nibp_sched_cfg_valid(&sched_cfg) && sched_pol.unsynced_period_s == 3600U, "60 min: aplicado");
	{
		/* Sesión sin hora en el RTC: medición de arranque a los 60 s y después cada «intervalo de día». */
		nibp_sched_state_t st;
		int runs = 0;

		g_tech.nibp_period_min = 10;
		(void)sched_apply_period();
		nibp_sched_begin(&st, &sched_cfg, &sched_pol, 1000U, false);
		for (uint32_t now = 1000U; now <= 1000U + 3600U; now++) {
			if (nibp_sched_poll(&st, &sched_cfg, &sched_pol, now) != NIBP_SCHED_NONE) {
				runs++;
			}
		}
		CHECK(runs == 1 + 6, "sin RTC, 1 h con intervalo de 10 min: arranque + 6 mediciones (%d)", runs);
	}

	printf("%s\n", g_fail ? "test_nibp_cycle: FALLA" : "test_nibp_cycle: OK");
	return g_fail ? 1 : 0;
}
