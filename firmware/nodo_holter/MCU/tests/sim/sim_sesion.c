/* sim_sesion.c - Simulación en el PC de la SESIÓN DE VALIDACIÓN completa (PROTOCOLO_VALIDACION.md §6, 15 min) con el
 * código REAL del firmware del build de prueba:
 *   - storage_sd.c (hilo SD: colas, armado de tramas, eventos, fs_sync, cierre) con CONFIG_HOLTER_TEST y su
 *     instrumentación de latencia; sd_format.c (formato de las tramas) y crc16.c;
 *   - nibp_sched.c con el policy del build de prueba (arranque a los 60 s, periodo 330 s, reintento de un ciclo
 *     omitido a los 30 s);
 *   - test_instr_calc.h (ventana de latencia, fórmula de la RAM y codificación del evento 18), con la misma lógica de
 *     tick de test_instr.c (marca en cada tick).
 * Lo que no corre aquí (y se modela): la adquisición (ECG sintético por fase, ciclos de presión físicos a 50 Hz) y el
 * calendario de los hilos (el hilo SD se atrasa a propósito: fs_sync cada 5 s, ráfagas durante la presión y una pausa
 * larga a los 8:07).
 *
 * Salidas (en el directorio de trabajo):
 *   sd/<archivo>.BIN        el .BIN tal como lo escribiría la tarjeta
 *   paquetes.csv            seq16,t_listo_ms  (cada Fast_Telemetry: contador y momento en que quedó listo en el MCU)
 *   verdad.txt              lo inyectado: tasas de desinflado, latencia máx de la SD, RAM pico, ruido de piso...
 * Uso: make -C tests sim   (ver tests/sim/run_sim.sh) */
#define CONFIG_HOLTER_TEST 1
#include "../../storage_sd.c"
#include "../../test_instr_calc.h"
#include "../../nibp_sched.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>

/* ---- lo que storage_sd.c toma de otros módulos ---- */
telemetry_t g_telemetry;
K_MUTEX_DEFINE(g_telemetry_mutex);
alarm_thresholds_t g_thresholds = { 120, 40, 180, 110, 90, 15 };
/* Parámetros del Modo Técnico (nvs_thresholds.c): la recta del sensor de presión va al encabezado del archivo. */
tech_params_t g_tech = { 1, 70, 65, NIBP_CAL_ZERO_MV, NIBP_CAL_SPAN_MV, NIBP_CAL_SPAN_MMHG, NIBP_PERIOD_DAY_MIN };
float nvs_tech_mv_per_mmhg(void) { return (g_tech.cal_span_mv - g_tech.cal_zero_mv) / g_tech.cal_span_mmhg; }
void alarm_manager_raise(uint8_t c) { (void)c; }
void alarm_manager_clear(uint8_t c) { (void)c; }
void ble_gatt_request_slow_telemetry(void) {}
void watchdog_feed_checkpoint(watchdog_checkpoint_t cp) { (void)cp; }
void watchdog_checkpoint_grace(watchdog_checkpoint_t cp, uint32_t ms) { (void)cp; (void)ms; }
#define EPOCH0 1793350800U   /* 2026-10-30 09:00:00 (epoch ingenuo: hora local como UTC) */
static int64_t T0_MS;        /* uptime del Iniciar */
uint32_t rtc_time_now_unix(void) { return EPOCH0 + (uint32_t)((stub_now_ms - T0_MS) / 1000); }
bool rtc_time_programmed(void) { return true; }
float battery_monitor_min_pack_v(void) { return 7.6f; }
void saadc_stream_get_stats(saadc_stream_stats_t *o) { memset(o, 0, sizeof(*o)); }
void nibp_control_get_stats(nibp_cycle_stats_t *o) { memset(o, 0, sizeof(*o)); }

/* ---- instrumentación de latencia: idéntica a test_instr.c (ventana con spinlock, us redondeados hacia abajo) ---- */
static ti_lat_window_t lat_win;
static double lat_max_true_ms;    /* máximo REAL de toda la sesión (para comparar con lo que lee el pipeline) */
static double lat_max_true_t;
static unsigned lat_frames;
static unsigned frames_in_windows;   /* las que entran en ventanas EMITIDAS (las de antes del 1er tick y después del último no) */

void test_instr_sd_frame(uint8_t type, uint32_t lat_cyc)
{
	(void)type;
	const uint32_t us = (uint32_t)(((uint64_t)lat_cyc * 1000000ULL) / STUB_CYC_PER_SEC);

	ti_lat_add(&lat_win, us);
	lat_frames++;
	if (us / 1000.0 > lat_max_true_ms) {
		lat_max_true_ms = us / 1000.0;
		lat_max_true_t = (stub_now_ms - T0_MS) / 1000.0;
	}
}

/* ---- RNG determinista ---- */
static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static double urand(void)
{
	rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
	return (double)(rng >> 11) / 9007199254740992.0;
}
static double grand(void)
{
	const double u1 = urand() + 1e-12, u2 = urand();

	return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

/* ---- el hilo SD, ejecutado a mano: avanza el reloj y procesa lo que haya ---- */
static void sd_thread_run(void)
{
	static cmd_item_t c;

	while (k_msgq_get(&cmd_q, &c, K_NO_WAIT) == 0) { handle_cmd(&c); }
	for (int i = 0; i < 20; i++) { process_queues(8U); }
	housekeeping(k_uptime_get());
}

/* ======================================================================================================== ECG */
#define FS 250
#define SESSION_S 900
static double t_beat_next = 0.4, rr_cur = 0.85;
static int phase_of(double t) { return t < 300 ? 0 : (t < 600 ? 1 : 2); }   /* 0 reposo, 1 ejercicio, 2 golpes */
static double beats[4096];
static unsigned n_beats;

static double gauss(double x, double m, double s) { return exp(-0.5 * (x - m) * (x - m) / (s * s)); }
static double beat_wave(double dt)   /* dt = t - t_R (s); en códigos del ADC */
{
	return 1300.0 * (0.12 * gauss(dt, -0.16, 0.025) - 0.12 * gauss(dt, -0.025, 0.010) + gauss(dt, 0.0, 0.011) -
			 0.18 * gauss(dt, 0.03, 0.010) + 0.30 * gauss(dt, 0.25, 0.045));
}

static int cuff_active;   /* 1 mientras la bomba o la válvula trabajan (interferencia en el ECG) */

static uint16_t ecg_sample(double t)
{
	const int ph = phase_of(t);
	const double hr = (ph == 0) ? 70.0 : (ph == 1) ? 130.0 : 92.0;

	while (t >= t_beat_next - 0.3 && n_beats < 4096) {   /* agenda latidos con 0,3 s de adelanto */
		beats[n_beats++] = t_beat_next;
		const double target = 60.0 / hr;
		rr_cur += 0.5 * (target - rr_cur);               /* la FC cambia en pocos latidos al cambiar de fase */
		t_beat_next += rr_cur * (1.0 + 0.03 * grand());
	}
	double x = 8192.0;
	for (int k = (int)n_beats - 1; k >= 0 && k >= (int)n_beats - 4; k--) {
		x += beat_wave(t - beats[k]);
	}
	const double sig = (ph == 0) ? 22.0 : (ph == 1) ? 70.0 : 45.0;
	x += sig * grand();
	if (ph == 1) {   /* ejercicio: deriva de línea de base y movimiento */
		x += 250.0 * sin(2 * M_PI * 0.33 * t) + 90.0 * sin(2 * M_PI * 2.1 * t);
	}
	if (ph == 2) {   /* golpes: un golpe por segundo sobre el broche (pico que decae) */
		const double dt = fmod(t - 600.0, 1.0);
		x += 700.0 * exp(-dt / 0.03) * (dt < 0.25) - 200.0 * exp(-dt / 0.15);
	}
	if (cuff_active) {   /* bomba/válvula: zumbido de 12 Hz */
		x += 25.0 * sin(2 * M_PI * 12.0 * t);
	}
	if (x < 700) { x = 700; }
	if (x > 14000) { x = 14000; }
	return (uint16_t)lround(x);
}

/* ======================================================================================================== presión */
#define MMHG_PER_CODE (0.2197265625 / 8.3333)
#define ZERO_CODE 868.4
enum { CY_IDLE, CY_SETTLE, CY_ZERO, CY_INFLATE, CY_HOLD, CY_DEFLATE, CY_VENT };
static struct {
	int st;
	double t_ph, p, rate, start_t;
	int run_kind, name;   /* name 0..2 = P1..P3 */
	unsigned zero_n;
	double rate_true[3], start_true[3];
	int out[3];
} cy = { .st = CY_IDLE };

static uint16_t g_dc[10], g_ac[10];
static unsigned g_n;
static uint32_t g_idx0, prs_idx;   /* prs_idx: índice de la muestra en curso, en la base de 250 Hz del ECG */
static void prs_group_flush(void)
{
	if (g_n > 0U) {
		(void)storage_put_pressure(rtc_time_now_unix(), g_idx0, g_dc, g_ac, (uint8_t)g_n);
		g_n = 0;
	}
}
static void prs_push(double mmhg, double ac)
{
	if (g_n == 0U) { g_idx0 = prs_idx; }
	g_dc[g_n] = (uint16_t)lround(ZERO_CODE + mmhg / MMHG_PER_CODE);
	g_ac[g_n] = (uint16_t)lround(8000 + ac);
	g_n++;
	if (g_n == 10U) { prs_group_flush(); }
}
static void ev(uint8_t kind, uint8_t code, int a, int b, int c, bool crit)
{
	const int16_t v[3] = { (int16_t)a, (int16_t)b, (int16_t)c };

	(void)storage_put_event(kind, code, rtc_time_now_unix(), v, crit);
}

static void cycle_start(int run_kind, int name, double t)
{
	cy.st = CY_SETTLE; cy.t_ph = 0; cy.p = 0; cy.run_kind = run_kind; cy.name = name; cy.zero_n = 0;
	cy.start_t = t;
	cy.rate = (name == 0) ? 3.00 : (name == 1) ? 3.25 : 2.90;   /* P2 algo rápida, P3 algo lenta: la verdad */
	cy.rate_true[name] = cy.rate;
	cy.start_true[name] = t;
	ev(SDF_EVT_CYCLE_START, (uint8_t)run_kind, 1800, 785, 0, false);
}

/* Una muestra de 50 Hz (cada 20 ms). t = s desde el Iniciar. prs_idx avanza siempre (base de 250 Hz). */
static void cycle_step(double t, int step)
{
	prs_idx = (uint32_t)step * 5U;   /* el SAADC usa la misma base de índice que el ECG (5 muestras de ECG por paso) */
	const double dt = 0.02;
	double mm = 0, ac = 0;
	int rec = 1;

	cy.t_ph += dt;
	switch (cy.st) {
	case CY_SETTLE:   /* batería 0,3 s + asentamiento del sensor 3 s: no se graba */
		rec = 0;
		if (cy.t_ph >= 3.3) { cy.st = CY_ZERO; cy.t_ph = 0; }
		break;
	case CY_ZERO:
		mm = 0.17 * grand();   /* ruido de piso inyectado: 0,17 mmHg */
		if (++cy.zero_n >= 50U) { prs_group_flush(); cy.st = CY_INFLATE; cy.t_ph = 0; }
		break;
	case CY_INFLATE:
		cuff_active = 1;
		cy.p += 15.0 * dt;
		mm = cy.p + 0.3 * grand();
		if (cy.p >= 180.0) { cy.st = CY_HOLD; cy.t_ph = 0; }
		break;
	case CY_HOLD:
		cy.p -= 0.05 * dt;
		mm = cy.p + 0.3 * grand();
		if (cy.t_ph >= 3.0) { cy.st = CY_DEFLATE; cy.t_ph = 0; }
		break;
	case CY_DEFLATE: {
		cy.p -= cy.rate * dt;
		const double env = exp(-0.5 * pow((cy.p - 95.0) / 25.0, 2.0));
		const double puls = 1.5 * env * sin(2 * M_PI * 1.2 * t);
		mm = cy.p + puls + 0.3 * sin(2 * M_PI * 10.0 * t) + 0.15 * grand();
		if (cy.name == 1) { mm += 2.0 * sin(2 * M_PI * 0.3 * t) + 0.6 * grand(); }           /* ejercicio */
		if (cy.name == 2) { const double d = fmod(t, 1.0); mm += 1.5 * exp(-d / 0.05); }  /* golpes */
		ac = 400.0 * env * sin(2 * M_PI * 1.2 * t);
		if (cy.p <= 40.0) { cy.st = CY_VENT; cy.t_ph = 0; }
		break;
	}
	case CY_VENT:
		cy.p *= exp(-dt / 0.9);
		mm = cy.p + 0.2 * grand();
		if (cy.t_ph >= 6.0) {
			prs_push(mm, ac);
			prs_group_flush();
			(void)storage_put_pressure_end();
			cuff_active = 0;
			const double dur = t - cy.start_t;
			const int valid = (cy.name != 1);   /* P2 en ejercicio: la estimación sale inválida (esperable) */

			cy.out[cy.name] = valid ? SDF_OUT_VALID : SDF_OUT_INVALID;
			ev(SDF_EVT_METRICS, 0, 1500, 5, 60, false);
			ev(SDF_EVT_METRICS, 1, (int)lround(cy.rate * 100), (int)lround(0.0), 785, false);
			if (valid) {
				ev(SDF_EVT_NIBP, 0, 930, 1220, 790, true);
			} else {
				ev(SDF_EVT_NIBP_INVALID, 1, 4, 0, 0, false);
			}
			ev(SDF_EVT_CYCLE_END, (uint8_t)cy.out[cy.name], (int)lround(dur * 10), (int)lround(cy.rate * 100),
			   1800, true);
			cy.st = CY_IDLE;
			return;
		}
		break;
	default:
		return;
	}
	if (rec) {
		prs_push(mm, ac);
	} else {
		prs_group_flush();
	}
}

/* ======================================================================================================== main */
int main(int argc, char **argv)
{
	(void)argc; (void)argv;
	if (system("rm -rf sd; mkdir -p sd") != 0) { return 1; }
	setenv("STUB_SD_ROOT", "sd", 1);
	FILE *fp = fopen("paquetes.csv", "w");
	FILE *fv = fopen("verdad.txt", "w");

	stub_now_ms = T0_MS = 123456;   /* uptime del Iniciar (cualquiera) */

	storage_sd_init();
	assert(storage_open(rtc_time_now_unix(), true, 82));
	sd_thread_run();
	assert(sd_state == SD_RECORDING);

	/* planificador REAL con el policy del build de prueba */
	const nibp_sched_cfg_t cfg = { .day_start_hour = 7, .day_end_hour = 23, .day_period_min = 30,
				       .night_period_min = 60 };
	const nibp_sched_policy_t pol = { .start_delay_s = 60, .retry_delay_s = 30, .late_max_s = 120,
					  .unsynced_period_s = 330 };
	nibp_sched_state_t sch;

	nibp_sched_begin(&sch, &cfg, &pol, (uint32_t)(T0_MS / 1000) + 1U, false);   /* el hilo NIBP lo ve ~1 s después */

	uint16_t blk[50];
	unsigned blk_n = 0;
	uint32_t ecg_idx = 0, blk_idx0 = 0;
	uint16_t seq = 41000;
	const double tick0 = 3.7;   /* primer tick de test_instr (rejilla de 10 s desde el arranque del MCU) */
	int tick_k = 0, was_active = 0;
	int stall_ms = 0;
	int p2_skipped = 0, n_cycles = 0;
	const uint32_t ram_static = 122620U;
	uint32_t ram_peak_true = 0;

	for (int step = 0; step < (SESSION_S + 2) * 50; step++) {   /* paso de 20 ms; un poco más que 15:00 */
		const double t = step * 0.02;

		/* --- ECG: 5 muestras por paso; un bloque (= Fast_Telemetry) cada 50 --- */
		for (int i = 0; i < 5; i++) {
			if (blk_n == 0U) { blk_idx0 = ecg_idx; }
			uint16_t s = ecg_sample((ecg_idx) / (double)FS);

			for (unsigned k = (n_beats > 6U) ? n_beats - 6U : 0U; k < n_beats; k++) {   /* bit 14: latido (~80 ms) */
				if ((uint32_t)lround((beats[k] + 0.08) * FS) == ecg_idx) { s |= 0x4000; }
			}
			blk[blk_n++] = s;
			ecg_idx++;
		}
		if (blk_n == 50U) {
			const uint8_t fl = (blk_idx0 < 500U) ? SD_FLAG_SETTLING : 0U;   /* ECG_SETTLE_MS = 2 s */

			(void)storage_put_ecg(rtc_time_now_unix(), blk_idx0, fl, blk, 50);   /* una pérdida queda en el cierre */
			fprintf(fp, "%u,%.3f\n", (unsigned)seq, (stub_now_ms - T0_MS) + 0.0);
			seq++;
			blk_n = 0;
		}

		/* --- NIBP: planificador cada 1 s; ciclo a 50 Hz --- */
		if (step % 50 == 0 && cy.st == CY_IDLE) {
			const nibp_sched_run_t r = nibp_sched_poll(&sch, &cfg, &pol, (uint32_t)(stub_now_ms / 1000));

			if (r != NIBP_SCHED_NONE) {
				const int name = (t < 300) ? 0 : (t < 600) ? 1 : 2;

				if (name == 1 && r == NIBP_SCHED_RUN_SLOT && !p2_skipped) {
					/* P2: la lectura de batería falla (I2C) -> ciclo omitido -> reintento a los 30 s */
					p2_skipped = 1;
					ev(SDF_EVT_CYCLE_SKIPPED, SDF_SKIP_BATT_READ, -32768, 4, -110, false);
					assert(nibp_sched_request_retry_any(&sch, &pol, (uint32_t)(stub_now_ms / 1000)));
				} else {
					cycle_start(r == NIBP_SCHED_RUN_START ? SDF_RUN_START :
						    r == NIBP_SCHED_RUN_RETRY ? SDF_RUN_RETRY : SDF_RUN_SLOT, name, t);
					n_cycles++;
				}
			}
		}
		if (cy.st != CY_IDLE) {
			cycle_step(t, step);
		}

		/* --- test_instr: tick cada 10 s (marca en cada tick; ventana de SD y RAM desde el segundo) --- */
		if (t >= tick0 + 10.0 * tick_k) {
			tick_k++;
			const uint32_t tnow = rtc_time_now_unix();
			const int16_t mk[3] = { 330, TEST_INSTR_VERSION, ti_bytes_to_16b(ram_static) };

			if (!was_active) {
				ti_lat_reset(&lat_win);
				(void)(storage_put_event(SDF_EVT_TEST, SDF_TEST_MARKER, tnow, mk, false));
			} else {
				int16_t v_sd[3];

				(void)(storage_put_event(SDF_EVT_TEST, SDF_TEST_MARKER, tnow, mk, false));
				ti_lat_encode(&lat_win, v_sd);
				frames_in_windows += lat_win.n;
				ti_lat_reset(&lat_win);
				/* RAM: las pilas se van usando más con el tiempo (escalera) y la presión toca más pila */
				const uint32_t unused = 30000U - (uint32_t)MIN(t, 600.0) * 4U - (cy.st != CY_IDLE ? 1200U : 0U);
				const uint32_t used = ti_ram_used(ram_static, unused, 1400U, 8192U, 1104U);

				if (used > ram_peak_true) { ram_peak_true = used; }
				const int16_t v_ram[3] = { ti_bytes_to_16b(MAX(used, ram_peak_true)), 1104, 212 };

				(void)(storage_put_event(SDF_EVT_TEST, SDF_TEST_SD, tnow, v_sd, false));
				(void)(storage_put_event(SDF_EVT_TEST, SDF_TEST_RAM, tnow, v_ram, false));
			}
			was_active = 1;
		}

		/* --- reloj y calendario del hilo SD: normalmente procesa cada 20 ms; a veces se atrasa --- */
		stub_now_ms += 20;
		const int ms = (int)(stub_now_ms - T0_MS);

		if (stall_ms <= 0) {
			if (ms % 5000 == 0) { stall_ms = 80; }                         /* fs_sync */
			if (cy.st == CY_DEFLATE && ms % 2400 == 0) { stall_ms = 180; }  /* escritura de presión + histórico */
			if (ms == 487000) { stall_ms = 640; }                            /* pausa larga de la tarjeta (8:07) */
		}
		if (stall_ms > 0) {
			stall_ms -= 20;
		} else {
			sd_thread_run();
		}
	}
	/* Detener: drena y cierra (lo que hace session.c) */
	sd_thread_run();
	assert(storage_close(SD_STOP_NORMAL, 100) || true);
	sd_thread_run();
	assert(sd_state == SD_IDLE);

	storage_stats_t stt;

	storage_get_stats(&stt);
	fprintf(fv, "rate_P1 %.2f\nrate_P2 %.2f\nrate_P3 %.2f\n", cy.rate_true[0], cy.rate_true[1], cy.rate_true[2]);
	fprintf(fv, "start_P1 %.2f\nstart_P2 %.2f\nstart_P3 %.2f\n", cy.start_true[0], cy.start_true[1], cy.start_true[2]);
	fprintf(fv, "cycles %d\nsigma_zero 0.17\n", n_cycles);
	fprintf(fv, "sd_max_ms %.3f\nsd_max_t %.2f\nsd_frames %u\nsd_frames_all %u\n", lat_max_true_ms, lat_max_true_t,
		frames_in_windows, lat_frames);
	fprintf(fv, "ram_peak %u\nram_static %u\n", (unsigned)ram_peak_true, (unsigned)(ti_bytes_to_16b(ram_static) * 16));
	fprintf(fv, "dropped_ecg %u\ndropped_prs %u\ndropped_evt %u\n", (unsigned)stt.dropped_ecg,
		(unsigned)stt.dropped_prs, (unsigned)stt.dropped_events);
	fprintf(fv, "packets %u\n", (unsigned)(uint16_t)(seq - 41000));
	fclose(fp);
	fclose(fv);
	printf("sim: %d ciclos, L_SD máx %.1f ms a los %.1f s, RAM pico %u B, perdidos ECG %u presión %u eventos %u\n",
	       n_cycles, lat_max_true_ms, lat_max_true_t, (unsigned)ram_peak_true, (unsigned)stt.dropped_ecg,
	       (unsigned)stt.dropped_prs, (unsigned)stt.dropped_events);
	return 0;
}
