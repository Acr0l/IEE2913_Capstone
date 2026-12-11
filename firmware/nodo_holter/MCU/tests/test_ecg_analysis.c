/* Prueba en PC de la cadena ECG REAL (ecg_analysis.c incluido entero, con el Zephyr simulado de zephyr_stub/).
 * Se alimentan muestras sintéticas a process_one_sample() y se observan alarmas, latidos y FC.
 *   make -C tests ecg
 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#include "app_config.h"
#include "diag.h"

/* Cuenta de latidos: se intercepta la macro vacía de diag.h antes de incluir el módulo. */
static unsigned h_beats;
#undef diag_ecg_beat
#define diag_ecg_beat(nr, hr) do { (void)(nr); (void)(hr); h_beats++; } while (0)

#include "../ecg_analysis.c"

/* ---- Stubs de lo que ecg_analysis.c necesita del resto del firmware ---- */
int64_t stub_now_ms;
int stub_log_enabled;
alarm_thresholds_t g_thresholds = { 120.0f, 40.0f, 160.0f, 100.0f, 90.0f, 20.0f };

static unsigned h_raise_q, h_clear_q;      /* ALM_MALA_CALIDAD por ECG */
static bool     h_q_active;
void alarm_manager_raise(uint8_t code) { (void)code; }
void alarm_manager_clear(uint8_t code) { (void)code; }
void alarm_manager_raise_src(uint8_t code, uint8_t src)
{
	if (code == ALM_MALA_CALIDAD && src == ALM_SRC_ECG) { h_raise_q++; h_q_active = true; }
}
void alarm_manager_clear_src(uint8_t code, uint8_t src)
{
	if (code == ALM_MALA_CALIDAD && src == ALM_SRC_ECG) { h_clear_q++; h_q_active = false; }
}
uint32_t rtc_time_now_unix(void) { return 0; }
system_state_t state_machine_get(void) { return SYS_STATE_ECG_ACQUISITION; }
bool state_machine_is_acquiring(system_state_t s) { (void)s; return true; }
int storage_put_ecg(uint32_t t, uint32_t i, uint8_t f, const uint16_t *s, uint8_t n)
{ (void)t; (void)i; (void)f; (void)s; (void)n; return 0; }
void watchdog_feed_checkpoint(watchdog_checkpoint_t cp) { (void)cp; }
int  saadc_stream_init(void) { return 0; }
int  saadc_stream_start(void) { return 0; }
void saadc_stream_stop(void) {}
bool saadc_stream_running(void) { return true; }
int  saadc_stream_get_batch(saadc_batch_t *b, k_timeout_t t) { (void)b; (void)t; return -1; }
bool saadc_stream_batch_valid(const saadc_batch_t *b) { (void)b; return true; }
void saadc_stream_publish_nibp(const saadc_batch_t *b) { (void)b; }
void saadc_stream_get_stats(saadc_stream_stats_t *o) { memset(o, 0, sizeof(*o)); }
int stub_dummy;

/* ---- Generador de ECG sintético ---- */
static double gauss(double t, double mu, double sg) { double z = (t - mu) / sg; return exp(-0.5 * z * z); }

/* Un latido de ECG en t (s) desde la R: amplitud en códigos ADC (R = amp). */
static double ecg_wave(double t, double amp)
{
	return amp * (0.12 * gauss(t, -0.16, 0.025) - 0.12 * gauss(t, -0.025, 0.010) + 1.00 * gauss(t, 0.0, 0.011) -
		      0.18 * gauss(t, 0.03, 0.010) + 0.30 * gauss(t, 0.25, 0.045));
}

static double rnd_gauss(void)
{
	double u1 = (rand() + 1.0) / (RAND_MAX + 2.0), u2 = (rand() + 1.0) / (RAND_MAX + 2.0);
	return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

typedef struct {
	double bpm, amp, white_sigma;     /* ruido blanco gaussiano (códigos) */
	double mains_amp;                 /* 50 Hz */
	double sine_amp, sine_hz;         /* senoidal de interferencia */
	double secs;
	double wander_amp, wander_hz;     /* deriva de línea base (respiración) */
	double step_at, step_amp;         /* un solo salto de nivel a los step_at s */
	double burst_at, burst_len, burst_sigma;   /* ráfaga de ruido blanco */
	double clip_hi;                   /* tope de la salida del AD8232 (códigos; 0 = 15000) */
	double sat_at, sat_len, sat_level;   /* salida clavada en sat_level (saturación) */
	double lo_at, lo_len;             /* electrodo suelto (lead-off) en ese tramo, con la salida en sat_level */
	double step_every;                /* saltos de ±step_amp cada step_every s (electrodo que se mueve) */
} scen_t;

static double rat_min, rat_med, rat_max;
static int cmpd(const void*a,const void*b){double x=*(double*)a,y=*(double*)b;return (x>y)-(x<y);}

static unsigned run_scenario(const scen_t *sc, unsigned *first_alarm_sample, double *hr_final, unsigned *beats_out)
{
	const int n = (int)(sc->secs * ECG_SAMPLE_RATE_HZ);
	static double rats[20000]; int nr_ = 0;
	const double rr = 60.0 / sc->bpm;
	unsigned beats_true = 0;

	ecg_chain_design();
	reset_r_wave_detector();
	ecg_chain_reset();
	have_prev_raw = false; signal_blanked = false; leads_off_now = false;
	saturation_run_count = 0; lead_ok_run = 0; noise_acc = 0; noise_hold = 0; noise_alarm = false; noisy_now = false;
	local_packet_idx = 0;
	ecg_running = true;
	h_beats = 0; h_raise_q = 0; h_clear_q = 0; h_q_active = false;
	*first_alarm_sample = 0;
	g_telemetry.heart_rate_bpm = 0;

	for (int i = 0; i < n; i++) {
		double t = (double)i / ECG_SAMPLE_RATE_HZ;
		double ph = fmod(t, rr);
		double x = 8192.0;
		if (ph > rr - 0.5) { ph -= rr; }              /* latido que viene */
		x += ecg_wave(ph, sc->amp);
		if (ph + rr < 0.5) { x += ecg_wave(ph + rr, sc->amp); }
		x += sc->white_sigma * rnd_gauss();
		x += sc->mains_amp * sin(2.0 * M_PI * 50.0 * t);
		x += sc->sine_amp * sin(2.0 * M_PI * sc->sine_hz * t);
		x += sc->wander_amp * sin(2.0 * M_PI * sc->wander_hz * t);
		if (sc->step_at > 0 && t >= sc->step_at) { x += sc->step_amp; }
		if (sc->step_every > 0 && ((int)(t / sc->step_every)) % 2 == 1) { x += sc->step_amp; }
		if (sc->burst_len > 0 && t >= sc->burst_at && t < sc->burst_at + sc->burst_len) { x += sc->burst_sigma * rnd_gauss(); }
		if (fabs(fmod(t, rr)) < 1.0 / ECG_SAMPLE_RATE_HZ) { beats_true++; }
		const bool in_lo = sc->lo_len > 0 && t >= sc->lo_at && t < sc->lo_at + sc->lo_len;
		const bool in_sat = sc->sat_len > 0 && t >= sc->sat_at && t < sc->sat_at + sc->sat_len;
		if (in_lo || in_sat) { x = sc->sat_level; }
		leads_off_now = in_lo;
		int32_t r = (int32_t)lrint(x);
		process_one_sample((int16_t)CLAMP(r, 1, sc->clip_hi > 0 ? (int32_t)sc->clip_hi : 15000), 0);
		if (i > 3 * ECG_SAMPLE_RATE_HZ && nr_ < 20000) { rats[nr_++] = rdet.spk / fmax(rdet.nrm, 1e-3); }
		if (h_raise_q && *first_alarm_sample == 0) { *first_alarm_sample = (unsigned)i + 1U; }
	}
	qsort(rats, nr_, sizeof(double), cmpd); rat_min = rats[nr_/100]; rat_med = rats[nr_/2]; rat_max = rats[nr_-1-nr_/100];
	*hr_final = g_telemetry.heart_rate_bpm;
	*beats_out = h_beats;
	return beats_true;
}


/* ---- Respuesta en frecuencia de las dos ramas (régimen permanente, senoidal de 1000 códigos) ---- */
static double branch_gain_db(double hz, bool display)
{
	const int n = 5 * ECG_SAMPLE_RATE_HZ, skip = 3 * ECG_SAMPLE_RATE_HZ;
	double acc = 0.0;
	int cnt = 0;

	ecg_chain_design();
	for (int i = 0; i < n; i++) {
		double x = 8192.0 + 1000.0 * sin(2.0 * M_PI * hz * i / ECG_SAMPLE_RATE_HZ);
		float d, y = ecg_chain_apply((float)x, &d);
		float o = display ? d : y;
		if (i >= skip) { acc += (double)o * o; cnt++; }
	}
	return 20.0 * log10(sqrt(2.0 * acc / cnt) / 1000.0);
}

/* Amplitud de T (a 0.25 s de la R) relativa a R en cada rama, con un ECG limpio de 75 lpm */
static void t_over_r(double *det, double *disp)
{
	const double rr = 0.8;
	double pk_r[2] = { 0, 0 }, pk_t[2] = { 0, 0 }, base[2] = { 0, 0 };
	ecg_chain_design();
	for (int i = 0; i < 12 * ECG_SAMPLE_RATE_HZ; i++) {
		double t = (double)i / ECG_SAMPLE_RATE_HZ, ph = fmod(t + 0.3, rr) - 0.3;   /* fase respecto a la R: -0.3..0.5 */
		double x = 8192.0 + ecg_wave(ph, 1500.0);
		float d, y = ecg_chain_apply((float)x, &d);
		if (t < 4.0) { continue; }
		/* La salida está retardada 24.5 muestras (98 ms): se mira la ventana corrida. */
		double phd = ph - 24.5 / ECG_SAMPLE_RATE_HZ;
		if (phd > -0.03 && phd < 0.03) { pk_r[0] = fmax(pk_r[0], fabs(y)); pk_r[1] = fmax(pk_r[1], fabs(d)); }
		if (phd > 0.15 && phd < 0.35) { pk_t[0] = fmax(pk_t[0], y);        pk_t[1] = fmax(pk_t[1], d); }
		if (phd > 0.37 && phd < 0.40) { base[0] = y; base[1] = d; }   /* segmento T-P: la línea de base del latido */
	}
	*det = (pk_t[0] - base[0]) / pk_r[0];
	*disp = (pk_t[1] - base[1]) / pk_r[1];
}

/* Continuidad del contador de secuencia de Fast_Telemetry ante un buffer perdido */
static int16_t fake_buf[SAADC_ECG_FRAMES_PER_BUF];
static saadc_batch_t mk_batch(uint32_t seq)
{
	for (unsigned i = 0; i < SAADC_ECG_FRAMES_PER_BUF; i++) { fake_buf[i] = (int16_t)(8192 + 100 * sin(0.3 * (seq * 50 + i))); }
	saadc_batch_t b = { .data = fake_buf, .seq = seq, .idx0 = seq * SAADC_ECG_FRAMES_PER_BUF, .nch = 1, .frames = SAADC_ECG_FRAMES_PER_BUF };
	return b;
}

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("  FALLA: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(int argc, char **argv)
{
	srand(12345);
	telemetry_init();
	ecg_chain_design();
	if (argc > 1 && strcmp(argv[1], "sweep") == 0) {
		double amps[] = { 600, 1500, 5000 };
		for (int a = 0; a < 3; a++) {
			for (double r = 0.02; r < 1.2; r *= 1.35) {
				scen_t sc = { 75, amps[a], r * amps[a], 0, 0, 0, 30 };
				unsigned first, beats; double hr;
				unsigned truth = run_scenario(&sc, &first, &hr, &beats);
				printf("amp=%5.0f sigma=%6.1f (%.2f R) beats %2u/%2u FC=%3.0f nrm=%.1f spk/nrm p1=%.1f med=%.1f p99=%.1f\n", amps[a], sc.white_sigma, r, beats, truth, hr, rdet.nrm, rat_min, rat_med, rat_max);
			}
		}
		return 0;
	}
	printf("== ecg_analysis (cadena real) ==\n");

	struct { const char *name; scen_t s; bool expect_alarm; bool expect_hr; } T[] = {
		{ "ECG limpio 75 lpm",                      { 75, 5000, 0,    0,    0,    0,  30 }, false, true  },
		{ "ECG limpio 75 lpm + red 50 Hz (500)",    { 75, 5000, 0,  500,    0,    0,  30 }, false, true  },
		{ "ruido blanco sigma=300",                 { 75, 5000, 300,  0,    0,    0,  30 }, false, true  },
		{ "ruido blanco sigma=1000",                { 75, 5000, 1000, 0,    0,    0,  30 }, true,  false },
		{ "ruido blanco sigma=2000",                { 75, 5000, 2000, 0,    0,    0,  30 }, true,  false },
		{ "senoidal 20 Hz escala completa",         { 75, 5000, 0,    0, 8000,   20,  30 }, true,  false },
		{ "senoidal 12 Hz grande (4000)",           { 75, 5000, 0,    0, 4000,   12,  30 }, true,  false },
		{ "sin ECG, solo ruido sigma=1500",         { 75,    0, 1500, 0,    0,    0,  30 }, true,  false },
		/* No deben dar alarma */
		{ "bradicardia limpia 40 lpm",              { 40, 5000, 0,    0,    0,    0,  40 }, false, true  },
		{ "taquicardia limpia 180 lpm",             {180, 5000, 0,    0,    0,    0,  30 }, false, true  },
		{ "R pequena (600) casi sin ruido",         { 75,  600, 12,   0,    0,    0,  30 }, false, true  },
		{ "deriva respiratoria 0.3 Hz (2000)",      { 75, 3000, 0,    0,    0,    0,  30, 2000, 0.3 }, false, true  },
		{ "un salto de nivel aislado (-5000)",      { 75, 3000, 0,    0,    0,    0,  30, 0, 0, 12, -5000 }, false, true  },
		{ "rafaga de ruido de 1.5 s",               { 75, 5000, 0,    0,    0,    0,  30, 0, 0, 0, 0, 12, 1.5, 1500 }, false, true  },
		{ "red 50 Hz fuerte (2500) sobre ECG",      { 75, 3000, 0, 2500,    0,    0,  30 }, false, true  },
		/* Casos de borde de la saturación (la salida del AD8232 no llega al riel: ~3,25 V = 14790 códigos) */
		{ "R alta que toca el tope en cada latido", { 75, 7000, 0,    0,    0,    0,  30, 0, 0, 0, 0, 0, 0, 0, 14790 }, false, true  },
		{ "saturación real 3 s (sin lead-off)",     { 75, 3000, 0,    0,    0,    0,  30, 0, 0, 0, 0, 0, 0, 0, 14790, 12, 3, 14790 }, true,  true  },
		{ "electrodo suelto 5 s (salida al tope)",  { 75, 3000, 0,    0,    0,    0,  30, 0, 0, 0, 0, 0, 0, 0, 14790, 0, 0, 14790, 12, 5 }, false, true  },
		/* Si la salida sí llegara al riel (15000): mismos resultados */
		{ "R alta que toca el riel en cada latido", { 75, 7000, 0,    0,    0,    0,  30, 0, 0, 0, 0, 0, 0, 0, 15000 }, false, true  },
		{ "electrodo suelto 5 s (salida al riel)",  { 75, 3000, 0,    0,    0,    0,  30, 0, 0, 0, 0, 0, 0, 0, 15000, 0, 0, 15000, 12, 5 }, false, true  },
		{ "saturación al riel bajo 3 s",            { 75, 3000, 0,    0,    0,    0,  30, 0, 0, 0, 0, 0, 0, 0, 15000, 12, 3, 20 }, true,  true  },
		{ "saltos de electrodo cada 4 s (movimiento)", { 75, 3000, 0, 0,    0,    0,  40, 0, 0, 0, 4000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 4 }, false, true  },
	};

	for (unsigned k = 0; k < sizeof(T) / sizeof(T[0]); k++) {
		unsigned first, beats;
		double hr;
		unsigned truth = run_scenario(&T[k].s, &first, &hr, &beats);

		printf("- %-40s latidos %3u/%3u  FC=%3.0f  alarma0x12: %s (primera a %.1f s, sube=%u baja=%u) spk/nrm p1=%.1f med=%.1f p99=%.1f\n",
		       T[k].name, beats, truth, hr, h_raise_q ? "SI" : "no", first / 250.0, h_raise_q, h_clear_q, rat_min, rat_med, rat_max);
		if (T[k].expect_alarm) {
			CHECK(h_raise_q > 0, "debía disparar la alarma de mala calidad");
		} else {
			CHECK(h_raise_q == 0, "NO debía disparar la alarma (falso positivo)");
		}
		if (T[k].expect_hr) {
			CHECK(fabs(hr - T[k].s.bpm) <= 3.0, "FC esperada %.0f, obtenida %.0f", T[k].s.bpm, hr);
		}
	}

	/* ---- Recuperación: 12 s de ruido fuerte al inicio y luego señal limpia: la alarma sube y se retira ---- */
	{
		scen_t sc = { 75, 3000, 0, 0, 0, 0, 40, 0, 0, 0, 0, 0.5, 12, 2000 };
		unsigned first, beats; double hr;
		run_scenario(&sc, &first, &hr, &beats);
		printf("- ruido 12 s y luego limpio: sube=%u baja=%u activa al final=%d FC=%.0f\n", h_raise_q, h_clear_q, h_q_active, hr);
		CHECK(h_raise_q == 1, "la alarma debía subir una sola vez (%u)", h_raise_q);
		CHECK(!h_q_active, "la alarma debía retirarse tras la señal sana");
		CHECK(fabs(hr - 75.0) <= 3.0, "la FC debía recuperarse (%.0f)", hr);
	}

	/* ---- Ramas de filtrado ---- */
	{
		const double hz[] = { 0.5, 1, 5, 10, 20, 25, 40, 50, 60, 100 };
		printf("- respuesta en frecuencia (dB):\n  Hz        ");
		for (unsigned k = 0; k < sizeof(hz) / sizeof(hz[0]); k++) { printf("%6.1f", hz[k]); }
		printf("\n  detección ");
		for (unsigned k = 0; k < sizeof(hz) / sizeof(hz[0]); k++) { printf("%6.1f", branch_gain_db(hz[k], false)); }
		printf("\n  telemetría");
		double g[10];
		for (unsigned k = 0; k < sizeof(hz) / sizeof(hz[0]); k++) { g[k] = branch_gain_db(hz[k], true); printf("%6.1f", g[k]); }
		printf("\n");
		CHECK(fabs(g[0] + 3.0) < 1.0,  "pasaaltos de telemetría: -3 dB a 0.5 Hz (%.1f)", g[0]);
		CHECK(g[1] > -1.0 && g[2] > -0.5 && g[3] > -0.5 && g[4] > -0.5, "telemetría plana 1-20 Hz");
		CHECK(g[5] > -1.5, "telemetría a 25 Hz (%.1f dB)", g[5]);
		CHECK(g[6] < -3.0 && g[6] > -9.0, "telemetría a 40 Hz cerca de -6 dB (%.1f)", g[6]);
		CHECK(g[7] < -30.0, "telemetría a 50 Hz debe rechazar la red (%.1f dB)", g[7]);
		CHECK(g[8] < -30.0 && g[9] < -40.0, "telemetría a 60/100 Hz (%.1f / %.1f)", g[8], g[9]);

		double td, tt;
		t_over_r(&td, &tt);
		printf("- onda T / onda R: detección %.2f, telemetría %.2f (original 0.30)\n", td, tt);
		CHECK(tt > 0.25 && tt < 0.42, "la rama de telemetría debe conservar la onda T (%.2f)", tt);
		CHECK(td < 0.18, "la de detección la atenúa (%.2f): por eso no se grafica", td);
	}

	/* ---- Contador de secuencia de Fast_Telemetry ---- */
	{
		telemetry_init();
		ecg_chain_design();
		ecg_running = true; have_seq = false; local_packet_idx = 0; sample_idx = 0;
		uint32_t seqs[6]; int ns = 0;
		const uint32_t order[] = { 0, 1, 2, 4, 5 };          /* se perdió el buffer 3 */
		for (unsigned k = 0; k < 5; k++) {
			saadc_batch_t b = mk_batch(order[k]);
			process_batch(&b);
			seqs[ns++] = g_telemetry.ecg_seq;
		}
		printf("- ecg_seq tras buffers 0,1,2,(3 perdido),4,5: %u %u %u %u %u\n", seqs[0], seqs[1], seqs[2], seqs[3], seqs[4]);
		CHECK(seqs[1] == seqs[0] + 1 && seqs[2] == seqs[1] + 1, "sin pérdidas el contador sube de a 1");
		CHECK(seqs[3] >= seqs[2] + 2, "un buffer perdido debe dejar un salto en el contador (%u -> %u)", seqs[2], seqs[3]);
		CHECK(seqs[4] == seqs[3] + 1, "tras el salto vuelve a subir de a 1");
	}
	printf(fails ? "ecg_analysis: %d FALLAS\n" : "ecg_analysis: OK\n", fails);
	return fails ? 1 : 0;
}
