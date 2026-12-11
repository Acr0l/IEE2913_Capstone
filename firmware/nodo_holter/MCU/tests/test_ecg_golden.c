/* Vector de referencia ("golden") del detector de onda R REAL del firmware, para la réplica del navegador.
 *
 * ecg_analysis.c se incluye entero (como en test_ecg_analysis.c) y se lo alimenta por process_batch() con
 * buffers de 50 muestras, igual que el hilo de Análisis: ECG sintético exigente (FC variable, extrasístoles,
 * pausas, cambios de amplitud, 50 Hz, deriva, ráfagas de ruido muscular, electrodo suelto, saturación, saltos
 * de nivel, códigos negativos y buffers perdidos). Se capturan:
 *   - las muestras tal como quedan en la SD (storage_put_ecg: código | bit 14 latido | bit 15 electrodo suelto)
 *   - cada latido informado (índice de muestra y FC publicada)
 * y se escriben en Nodo/test/fixtures/: test_mcu_replica.js exige que McuEcgReplica (holter_db.js) dé
 * EXACTAMENTE los mismos latidos y la misma FC a partir de las muestras de la SD.
 *
 *   make -C tests golden      (regenera los archivos; la prueba de Node los usa sin compilar nada)
 *
 * También comprueba aquí mismo que las marcas de la SD (bit 14) coinciden con los latidos informados.
 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

#include "app_config.h"
#include "diag.h"

#define MAX_BEATS 4000
static uint32_t g_beat_idx[MAX_BEATS];
static uint16_t g_beat_hr[MAX_BEATS];
static unsigned g_nbeats;
#undef diag_ecg_beat
#define diag_ecg_beat(nr, hr) do { (void)(nr); if (g_nbeats < MAX_BEATS) { g_beat_idx[g_nbeats] = sample_idx; \
	g_beat_hr[g_nbeats] = (uint16_t)(hr); g_nbeats++; } } while (0)

#include "../ecg_analysis.c"

/* ---- Stubs de lo que ecg_analysis.c necesita del resto del firmware ---- */
int64_t stub_now_ms;
int stub_log_enabled;
alarm_thresholds_t g_thresholds = { 120.0f, 40.0f, 160.0f, 100.0f, 90.0f, 20.0f };
void alarm_manager_raise(uint8_t code) { (void)code; }
void alarm_manager_clear(uint8_t code) { (void)code; }
void alarm_manager_raise_src(uint8_t code, uint8_t src) { (void)code; (void)src; }
void alarm_manager_clear_src(uint8_t code, uint8_t src) { (void)code; (void)src; }
uint32_t rtc_time_now_unix(void) { return 0; }
system_state_t state_machine_get(void) { return SYS_STATE_ECG_ACQUISITION; }
bool state_machine_is_acquiring(system_state_t s) { (void)s; return true; }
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

#define SECS     600
#define N_SAMP   (SECS * ECG_SAMPLE_RATE_HZ)
static uint16_t sd[N_SAMP];   /* lo que queda en la SD (0xFFFF = sin dato) */

int storage_put_ecg(uint32_t t, uint32_t i, uint8_t f, const uint16_t *s, uint8_t n)
{
	(void)t; (void)f;
	for (unsigned k = 0; k < n && i + k < N_SAMP; k++) {
		sd[i + k] = s[k];
	}
	return 0;
}

/* ---- ECG sintético ---- */
static uint32_t rng = 12345u;
static double urand(void) { rng = rng * 1664525u + 1013904223u; return (rng >> 8) / 16777216.0; }
static double grand(void) { double u1 = urand() + 1e-12, u2 = urand(); return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2); }
static double gauss(double t, double mu, double sg) { double z = (t - mu) / sg; return exp(-0.5 * z * z); }

/* Latido normal (w = 1) o ancho (extrasístole ventricular, w > 1) en t (s) desde la R. */
static double beat_wave(double t, double amp, double w, double tamp)
{
	return amp * (0.12 * gauss(t, -0.16, 0.025) - 0.12 * gauss(t, -0.025 * w, 0.010 * w) + 1.00 * gauss(t, 0.0, 0.011 * w) -
		      0.18 * gauss(t, 0.03 * w, 0.010 * w) + tamp * gauss(t, 0.25, 0.045));
}

#define MAX_TRUE 3000
static double true_t[MAX_TRUE], true_amp[MAX_TRUE], true_w[MAX_TRUE], true_tamp[MAX_TRUE];
static unsigned n_true;

int main(int argc, char **argv)
{
	const char *out_bin = argc > 1 ? argv[1] : "mcu_ecg_golden.bin";
	const char *out_json = argc > 2 ? argv[2] : "mcu_ecg_golden.json";

	/* Latidos verdaderos: FC con paseo aleatorio 45-170 lpm, 3 % extrasístoles (adelantadas, anchas, altas),
	 * 1 % pausas (latido que falta), amplitud que cambia lentamente, T alta en un tramo. */
	double t = 0.6, bpm = 72.0, amp = 1500.0;
	while (t < SECS - 0.5 && n_true < MAX_TRUE) {
		bpm += 4.0 * grand(); bpm = fmin(170.0, fmax(45.0, bpm));
		amp += 60.0 * grand(); amp = fmin(3000.0, fmax(350.0, amp));
		double rr = 60.0 / bpm;
		const double u = urand();
		double w = 1.0, a = amp, ta = (t > 200 && t < 260) ? 0.75 : 0.30;
		if (u < 0.03) { rr *= 0.65; w = 2.2; a = amp * 1.4; }      /* extrasístole: adelantada y ancha */
		else if (u < 0.04) { t += rr; }                             /* pausa: un latido que no ocurre */
		t += rr;
		true_t[n_true] = t; true_amp[n_true] = a; true_w[n_true] = w; true_tamp[n_true] = ta; n_true++;
	}

	/* Eventos de señal (s): electrodo suelto, saturación, saltos, ráfagas de ruido, códigos negativos. */
	struct { double a, b; } lo[] = { { 95.0, 103.3 }, { 330.2, 331.0 }, { 470.0, 478.6 } };
	struct { double a, b; } sat[] = { { 150.0, 151.5 }, { 400.0, 400.06 } };
	struct { double a, b, sg; } burst[] = { { 60.0, 66.0, 250.0 }, { 280.0, 284.0, 600.0 }, { 520.0, 540.0, 120.0 } };
	const double steps[] = { 120.0, 121.0, 300.0, 450.5 };
	struct { double a, b; } neg[] = { { 560.0, 560.4 } };

	ecg_chain_design();
	ecg_analysis_start();   /* estado de sesión a cero (como al iniciar el monitoreo) */
	for (unsigned i = 0; i < N_SAMP; i++) {
		sd[i] = SDF_NO_DATA;
	}

	static int16_t buf[SAADC_ECG_FRAMES_PER_BUF];
	uint32_t seq = 0;
	unsigned drops = 0;
	double level = 8192.0;
	unsigned next_beat = 0;
	bool lead_state = false;   /* lead_off.c con antirrebote: se informa por buffer, con un buffer de retraso */

	for (uint32_t idx0 = 0; idx0 < N_SAMP; idx0 += SAADC_ECG_FRAMES_PER_BUF, seq++) {
		bool any_lo = false;

		for (unsigned k = 0; k < SAADC_ECG_FRAMES_PER_BUF; k++) {
			const unsigned i = idx0 + k;
			const double ts = (double)i / ECG_SAMPLE_RATE_HZ;
			double x = 0.0;

			while (next_beat < n_true && true_t[next_beat] < ts - 0.6) {
				next_beat++;
			}
			for (unsigned b = next_beat; b < n_true && true_t[b] < ts + 0.4; b++) {
				x += beat_wave(ts - true_t[b], true_amp[b], true_w[b], true_tamp[b]);
			}
			level = 8192.0;
			for (unsigned s = 0; s < sizeof(steps) / sizeof(steps[0]); s++) {
				if (ts >= steps[s]) { level += (s & 1U) ? -5200.0 : 5200.0; }
			}
			x += level + 400.0 * sin(2.0 * M_PI * 0.25 * ts) + 120.0 * sin(2.0 * M_PI * 50.0 * ts) +
			     15.0 * grand();
			for (unsigned s = 0; s < sizeof(burst) / sizeof(burst[0]); s++) {
				if (ts >= burst[s].a && ts < burst[s].b) { x += burst[s].sg * grand(); }
			}
			bool in_lo = false;
			for (unsigned s = 0; s < sizeof(lo) / sizeof(lo[0]); s++) {
				if (ts >= lo[s].a && ts < lo[s].b) { in_lo = true; }
			}
			for (unsigned s = 0; s < sizeof(sat) / sizeof(sat[0]); s++) {
				if (ts >= sat[s].a && ts < sat[s].b) { x = 14900.0 + 5.0 * grand(); }
			}
			if (in_lo) { x = 15010.0 + 3.0 * grand(); any_lo = true; }
			for (unsigned s = 0; s < sizeof(neg) / sizeof(neg[0]); s++) {
				if (ts >= neg[s].a && ts < neg[s].b) { x = -6.0 + 4.0 * grand(); }
			}
			long r = lrint(x);
			buf[k] = (int16_t)(r < -32768 ? -32768 : (r > 32767 ? 32767 : r));
		}

		/* Buffer perdido (~0.3 %): el hilo no lo ve; process_batch() detecta el salto de secuencia. */
		if (idx0 > 10 * ECG_SAMPLE_RATE_HZ && urand() < 0.003) {
			drops++;
			lead_state = any_lo;
			continue;
		}
		g_telemetry.electrode_status = lead_state ? 1U : 0U;
		lead_state = any_lo;   /* el antirrebote informa con un buffer de retraso */
		saadc_batch_t bt = { .data = buf, .seq = seq, .idx0 = idx0, .nch = 1, .frames = SAADC_ECG_FRAMES_PER_BUF };
		(void)process_batch(&bt);
	}
	if (raw_blk_n > 0U) {
		(void)storage_put_ecg(raw_blk_t, raw_blk_idx, raw_blk_flags, raw_blk_s, raw_blk_n);
	}

	/* Las marcas de la SD (bit 14) deben ser exactamente los latidos informados. */
	int fails = 0;
	unsigned marks = 0, lead_samples = 0, b = 0;
	for (unsigned i = 0; i < N_SAMP; i++) {
		if (sd[i] == SDF_NO_DATA) { continue; }
		if (sd[i] & SDF_ECG_LEADOFF) { lead_samples++; }
		if ((sd[i] & SDF_ECG_RMARK) && (sd[i] & SDF_ECG_LEADOFF)) { printf("  FALLA: bits 14 y 15 juntos en %u\n", i); fails++; }
		if (sd[i] & SDF_ECG_RMARK) {
			marks++;
			if (b >= g_nbeats || g_beat_idx[b] != i) { printf("  FALLA: marca en %u sin latido informado\n", i); fails++; }
			b++;
		}
	}
	if (marks != g_nbeats) { printf("  FALLA: %u marcas en la SD y %u latidos informados\n", marks, g_nbeats); fails++; }

	FILE *fb = fopen(out_bin, "wb");
	if (!fb) { perror(out_bin); return 1; }
	for (unsigned i = 0; i < N_SAMP; i++) { const uint8_t le[2] = { (uint8_t)(sd[i] & 0xFF), (uint8_t)(sd[i] >> 8) }; fwrite(le, 1, 2, fb); }
	fclose(fb);

	FILE *fj = fopen(out_json, "w");
	if (!fj) { perror(out_json); return 1; }
	fprintf(fj, "{\n  \"note\": \"Generado por MCU/tests/test_ecg_golden.c (make -C tests golden). No editar.\",\n");
	fprintf(fj, "  \"fs\": %d, \"samples\": %u,\n", ECG_SAMPLE_RATE_HZ, (unsigned)N_SAMP);
	fprintf(fj, "  \"consts\": { \"SAT_LOW\": %d, \"SAT_HIGH\": %d, \"SAT_BLANK\": %d, \"STEP_CODES\": %d, \"MAX_CODE\": %d,"
		    " \"REFRACTORY\": %d, \"PEAK_WINDOW\": %d, \"LEARN\": %d, \"SEARCHBACK\": %d, \"HR_STALE\": %d,"
		    " \"HR_MEDIAN_BEATS\": %d, \"RR_RESET\": %d, \"HR_MIN\": %d, \"HR_MAX\": %d, \"NOTCH_SECTIONS\": %d,"
		    " \"FIR_TAPS\": %d, \"THRESHOLD_FRAC\": %.9g, \"SPK_ALPHA\": %.9g, \"NOISE_K\": %.9g, \"MIN_THRESHOLD\": %.9g,"
		    " \"RR_LOW\": %.9g, \"RR_HIGH\": %.9g, \"NOTCH_F0\": %.9g, \"NOTCH_Q\": %.9g, \"HP_FC\": %.9g, \"HP_Q\": %.9g,"
		    " \"FIR_FC\": %.9g },\n",
		(int)ADC_SATURATION_LOW_CODE, (int)ADC_SATURATION_HIGH_CODE, (int)SAT_BLANK_SAMPLES, (int)ECG_STEP_BLANK_CODES,
		(int)ADC_MAX_CODE, (int)ECG_R_WAVE_REFRACTORY_SAMPLES, (int)ECG_R_PEAK_WINDOW_SAMPLES, (int)ECG_R_LEARN_SAMPLES,
		(int)ECG_R_SEARCHBACK_SAMPLES, (int)ECG_HR_STALE_SAMPLES, (int)ECG_HR_MEDIAN_BEATS, (int)ECG_RR_OUTLIER_RESET,
		(int)ECG_HR_MIN_BPM, (int)ECG_HR_MAX_BPM, (int)ECG_NOTCH_SECTIONS, (int)ECG_FIR_LP_TAPS,
		(double)ECG_R_THRESHOLD_FRAC, (double)ECG_R_SPK_ALPHA, (double)ECG_R_NOISE_K, (double)ECG_R_WAVE_MIN_THRESHOLD,
		(double)ECG_RR_OUTLIER_LOW, (double)ECG_RR_OUTLIER_HIGH, (double)ECG_NOTCH_F0_HZ, (double)ECG_NOTCH_Q,
		(double)ECG_HP_CUTOFF_HZ, (double)ECG_HP_Q, (double)ECG_FIR_LP_CUTOFF_HZ);
	fprintf(fj, "  \"drops\": %u, \"lead_samples\": %u,\n  \"beats\": [", drops, lead_samples);
	for (unsigned i = 0; i < g_nbeats; i++) { fprintf(fj, "%s[%u,%u]", i ? "," : "", g_beat_idx[i], g_beat_hr[i]); }
	fprintf(fj, "],\n  \"true_r\": [");
	for (unsigned i = 0; i < n_true; i++) { fprintf(fj, "%s%u", i ? "," : "", (unsigned)lrint(true_t[i] * ECG_SAMPLE_RATE_HZ)); }
	fprintf(fj, "]\n}\n");
	fclose(fj);

	printf("golden ECG: %u latidos verdaderos, %u informados por el firmware, %u buffers perdidos, %u muestras con "
	       "electrodo suelto -> %s, %s\n", n_true, g_nbeats, drops, lead_samples, out_bin, out_json);
	printf("golden ECG: %s\n", fails ? "FALLA" : "OK");
	return fails ? 1 : 0;
}
