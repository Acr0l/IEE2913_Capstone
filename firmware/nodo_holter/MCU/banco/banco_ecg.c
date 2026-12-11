/* banco_ecg.c — Análisis del ECG en el banco, con la MISMA cadena y el MISMO detector de producción.
 *
 * Producción (ecg_analysis.c) está atado a la sesión, las alarmas, la SD y el SAADC por PPI; aquí se repite su
 * procesamiento muestra a muestra sobre lo que entrega el muestreo del banco (banco_sen.c), con las constantes de
 * app_config.h y los filtros de filters.c:
 *   - integridad: electrodo suelto, saturación sostenida (ECG_SAT_*) y saltos bruscos (ECG_STEP_BLANK_*) reinician
 *     la cadena y el detector, igual que en producción;
 *   - rama de DETECCIÓN (notch 50/100 Hz -> pasaaltos 7 Hz -> FIR 25 Hz) -> detector de onda R por derivada con
 *     umbral adaptativo -> FC = 60 fs / mediana de los últimos R-R, con descarte de R-R anómalos;
 *   - rama de TELEMETRÍA (pasaaltos 0,5 Hz -> FIR 40 Hz): la señal que grafica el dashboard.
 * Lo que no se repite: alarmas (taqui/bradicardia, 0x10/0x12) y el acumulador de ruido con fuga; aquí la calidad se
 * informa directa como spk/nrm del detector. Solo corre a ECG_SAMPLE_RATE_HZ (los filtros se diseñan para esa fs).
 */
#include "banco_ecg.h"
#include "app_config.h"
#include "filters.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <math.h>
#include <string.h>

LOG_MODULE_REGISTER(banco_ecg, LOG_LEVEL_INF);

#define FS                 ECG_SAMPLE_RATE_HZ
#define HP_Q               0.70710678f
#define SAT_MARGIN_CODE    ((ECG_SAT_MARGIN_MV * (ADC_MAX_CODE + 1)) / ADC_FULL_SCALE_MV)
#define SAT_LO_CODE        SAT_MARGIN_CODE
#define SAT_HI_CODE        (ADC_REACHABLE_MAX_CODE - SAT_MARGIN_CODE)
#define SAT_BLANK_SAMPLES  ((ECG_SAT_BLANK_MS * FS) / 1000)
#define AMP_WIN_SAMPLES    (2 * FS)   /* amplitud pico a pico de la rama de telemetría: ventanas de 2 s */

BUILD_ASSERT(BANCO_SEN_CODES == ADC_MAX_CODE + 1, "banco y producción con la misma resolución del SAADC");

/* ---- Cadena (copia de ecg_analysis.c: mismas etapas, mismo cebado) ---- */
static struct {
	biquad_t      notch[ECG_NOTCH_SECTIONS];
	biquad_t      hp;
	fir_lowpass_t lp;
	biquad_t      disp_hp;
	fir_lowpass_t disp_lp;
	float         disp_dc;
	bool          primed;
} ch;

static bool designed;

static float chain_apply(float x, float *disp)
{
	if (!ch.primed) {
		float v = x;

		for (int k = 0; k < ECG_NOTCH_SECTIONS; k++) {
			v = biquad_prime(&ch.notch[k], v);
		}
		v = biquad_prime(&ch.hp, v);
		fir_lowpass_prime(&ch.lp, v);
		ch.disp_dc = x;
		(void)biquad_prime(&ch.disp_hp, 0.0f);
		fir_lowpass_prime(&ch.disp_lp, 0.0f);
		ch.primed = true;
	}
	*disp = fir_lowpass_apply(&ch.disp_lp, biquad_apply(&ch.disp_hp, x - ch.disp_dc));

	float v = x;

	for (int k = 0; k < ECG_NOTCH_SECTIONS; k++) {
		v = biquad_apply(&ch.notch[k], v);
	}
	v = biquad_apply(&ch.hp, v);
	return fir_lowpass_apply(&ch.lp, v);
}

/* ---- Detector de onda R (copia de detect_r_wave de ecg_analysis.c) ---- */
static struct {
	float    prev;
	bool     have_prev;
	uint32_t n;
	float    max_d;
	float    spk;
	float    nrm;
	uint32_t since;
	uint32_t miss;
	uint16_t win;
	float    peak;
	uint32_t cross_nr;
} rd;

static uint32_t rr_buf[ECG_HR_MEDIAN_BEATS];
static uint8_t  rr_count;
static uint8_t  rr_outlier_run;
static bool     have_prev_r;

static void detector_reset(void)
{
	memset(&rd, 0, sizeof(rd));
	rd.nrm = ECG_R_WAVE_MIN_THRESHOLD / ECG_R_NOISE_K;
	rd.since = ECG_R_WAVE_REFRACTORY_SAMPLES;
	have_prev_r = false;
	rr_count = 0U;
	rr_outlier_run = 0U;
}

static bool detect_r_wave(float x, uint32_t *nr_out)
{
	if (!rd.have_prev) {
		rd.prev = x;
		rd.have_prev = true;
		return false;
	}
	const float d = fabsf(x - rd.prev);

	rd.prev = x;
	rd.n++;
	if (rd.win == 0 && rd.since >= ECG_R_WAVE_REFRACTORY_SAMPLES) {
		rd.nrm += (fminf(d, 3.0f * rd.nrm + 2.0f) - rd.nrm) / 64.0f;
	}
	if (rd.since < UINT32_MAX) {
		rd.since++;
	}
	if (rd.n <= ECG_R_LEARN_SAMPLES) {
		rd.max_d = fmaxf(rd.max_d, d);
		if (rd.n == ECG_R_LEARN_SAMPLES) {
			rd.spk = 0.5f * rd.max_d;
		}
		return false;
	}
	if (rd.win > 0) {
		rd.peak = fmaxf(rd.peak, d);
		if (--rd.win == 0) {
			float pk = rd.peak;

			if (rd.spk > 0.0f) {
				pk = fminf(pk, 2.0f * rd.spk);
				rd.spk += ECG_R_SPK_ALPHA * (pk - rd.spk);
			} else {
				rd.spk = pk;
			}
			rd.miss = 0;
			*nr_out = rd.cross_nr;
			return true;
		}
		return false;
	}

	float thr = fmaxf(ECG_R_WAVE_MIN_THRESHOLD, ECG_R_NOISE_K * rd.nrm);

	thr = fmaxf(thr, ECG_R_THRESHOLD_FRAC * rd.spk);
	if (d > thr && rd.since >= ECG_R_WAVE_REFRACTORY_SAMPLES) {
		rd.cross_nr = rd.since;
		rd.since = 0;
		rd.win = ECG_R_PEAK_WINDOW_SAMPLES - 1U;
		rd.peak = d;
		return false;
	}
	if (++rd.miss >= ECG_R_SEARCHBACK_SAMPLES) {
		rd.spk *= 0.5f;
		rd.miss = ECG_R_SEARCHBACK_SAMPLES / 2U;
	}
	return false;
}

static float rr_median(void)
{
	uint32_t s[ECG_HR_MEDIAN_BEATS];

	memcpy(s, rr_buf, sizeof(uint32_t) * rr_count);
	for (uint8_t i = 1; i < rr_count; i++) {
		const uint32_t v = s[i];
		int j = (int)i - 1;

		while (j >= 0 && s[j] > v) {
			s[j + 1] = s[j];
			j--;
		}
		s[j + 1] = v;
	}
	if (rr_count & 1U) {
		return (float)s[rr_count / 2U];
	}
	return 0.5f * ((float)s[rr_count / 2U - 1U] + (float)s[rr_count / 2U]);
}

/* ---- Lo que se publica (lo lee el hilo del núcleo para el estado) ---- */
static atomic_t pub_bpm;        /* 0 = sin FC vigente */
static atomic_t pub_beats;
static atomic_t pub_rr_ms;
static atomic_t pub_rechazos;   /* R-R descartados por anómalos o fuera de 20..300 lpm */
static atomic_t pub_snr_x10;
static atomic_t pub_amp_uv;     /* pico a pico de la rama de telemetría en el pin, últimos 2 s (µV) */
static atomic_t pub_flags;      /* BANCO_ECG_F_* */
static atomic_t pub_activo;

static uint32_t sat_run;
static int32_t  prev_raw;
static bool     have_prev_raw;
static bool     blanked;
static float    amp_min, amp_max;
static uint32_t amp_n;

static void hr_on_beat(uint32_t nr)
{
	if (rr_count >= 3) {
		const float med = rr_median();

		if ((float)nr < ECG_RR_OUTLIER_LOW * med || (float)nr > ECG_RR_OUTLIER_HIGH * med) {
			if (++rr_outlier_run < ECG_RR_OUTLIER_RESET) {
				atomic_inc(&pub_rechazos);
				return;
			}
			rr_count = 0;
		}
	}
	rr_outlier_run = 0;
	if (rr_count >= ECG_HR_MEDIAN_BEATS) {
		memmove(rr_buf, rr_buf + 1, sizeof(uint32_t) * (ECG_HR_MEDIAN_BEATS - 1U));
		rr_count = ECG_HR_MEDIAN_BEATS - 1U;
	}
	rr_buf[rr_count++] = nr;
	atomic_set(&pub_rr_ms, (atomic_val_t)((nr * 1000U) / FS));
	if (rr_count < 3) {
		return;
	}
	const float hrf = (60.0f * (float)FS) / rr_median();

	if (hrf < (float)ECG_HR_MIN_BPM || hrf > (float)ECG_HR_MAX_BPM) {
		atomic_inc(&pub_rechazos);
		return;
	}
	atomic_set(&pub_bpm, (atomic_val_t)(hrf + 0.5f));
}

static void restart(void)
{
	ch.primed = false;
	detector_reset();
	atomic_set(&pub_bpm, 0);
}

void banco_ecg_init(void)
{
	int rc = 0;

	for (int k = 0; k < ECG_NOTCH_SECTIONS; k++) {
		rc |= biquad_notch_init(&ch.notch[k], (float)(k + 1) * ECG_NOTCH_F0_HZ, ECG_NOTCH_Q, (float)FS);
	}
	rc |= biquad_highpass_init(&ch.hp, ECG_HP_CUTOFF_HZ, HP_Q, (float)FS);
	rc |= fir_lowpass_init(&ch.lp, ECG_FIR_LP_TAPS, ECG_FIR_LP_CUTOFF_HZ, (float)FS);
	rc |= biquad_highpass_init(&ch.disp_hp, ECG_DISP_HP_CUTOFF_HZ, HP_Q, (float)FS);
	rc |= fir_lowpass_init(&ch.disp_lp, ECG_DISP_FIR_TAPS, ECG_DISP_FIR_CUTOFF_HZ, (float)FS);
	designed = (rc == 0);
	if (!designed) {
		LOG_ERR("ECG: no se pudieron diseñar los filtros (rc=%d)", rc);
	}
	banco_ecg_reset(false);
}

void banco_ecg_reset(bool activo)
{
	restart();
	sat_run = 0U;
	have_prev_raw = false;
	blanked = false;
	amp_n = 0U;
	atomic_set(&pub_beats, 0);
	atomic_set(&pub_rr_ms, 0);
	atomic_set(&pub_rechazos, 0);
	atomic_set(&pub_snr_x10, 0);
	atomic_set(&pub_amp_uv, 0);
	atomic_set(&pub_flags, 0);
	atomic_set(&pub_activo, (activo && designed) ? 1 : 0);
}

bool banco_ecg_sample(uint16_t raw, bool leadoff, uint16_t *disp_code, uint8_t *r_mark)
{
	*disp_code = (uint16_t)ECG_TELEMETRY_OFFSET_CODE;
	*r_mark = 0U;
	if (!designed) {
		return false;
	}

	/* Integridad, igual que process_one_sample(). */
	sat_run = (raw <= SAT_LO_CODE || raw >= SAT_HI_CODE) ? sat_run + 1U : 0U;
	const bool saturated = sat_run >= SAT_BLANK_SAMPLES;
	const bool blank = leadoff || saturated;
	bool step = false;

	if (blank) {
		if (!blanked) {
			restart();
		}
	} else if (blanked) {
		restart();
	} else if (have_prev_raw) {
		const int32_t dv = (int32_t)raw - prev_raw;

		if (dv > ECG_STEP_BLANK_CODES || dv < -ECG_STEP_BLANK_CODES) {
			restart();
			step = true;
		}
	}
	blanked = blank;
	prev_raw = raw;
	have_prev_raw = true;

	float disp;
	const float det = chain_apply((float)raw, &disp);
	const int32_t dc = (int32_t)lroundf(disp) + ECG_TELEMETRY_OFFSET_CODE;

	*disp_code = (uint16_t)CLAMP(dc, 0, ADC_MAX_CODE);

	bool beat = false;
	uint32_t nr = 0U;

	if (!blank && detect_r_wave(det, &nr)) {
		beat = true;
		atomic_inc(&pub_beats);
		/* El aviso llega al cerrar la ventana de pico: el cruce fue ECG_R_PEAK_WINDOW_SAMPLES - 1 muestras antes. */
		*r_mark = (uint8_t)ECG_R_PEAK_WINDOW_SAMPLES;
		if (have_prev_r && nr > 0U) {
			hr_on_beat(nr);
		}
		have_prev_r = true;
	}

	/* FC vigente (igual que producción): sin cruces del umbral por ECG_HR_STALE_MS se retira la FC y se descarta el
	 * historial de R-R, así la próxima FC sale solo de latidos nuevos. */
	if (atomic_get(&pub_bpm) != 0 && rd.since >= ECG_HR_STALE_SAMPLES) {
		atomic_set(&pub_bpm, 0);
		have_prev_r = false;
		rr_count = 0U;
		rr_outlier_run = 0U;
	}

	/* Amplitud de la rama de telemetría (para saber cuánto QRS llega al pin) */
	if (amp_n == 0U) {
		amp_min = amp_max = disp;
	} else {
		amp_min = fminf(amp_min, disp);
		amp_max = fmaxf(amp_max, disp);
	}
	if (++amp_n >= AMP_WIN_SAMPLES) {
		const float uv = (amp_max - amp_min) * ((float)ADC_FULL_SCALE_MV * 1000.0f / (float)(ADC_MAX_CODE + 1));

		atomic_set(&pub_amp_uv, (atomic_val_t)MIN(uv, 3600000.0f));
		amp_n = 0U;
	}

	/* Calidad: spk / nrm del detector (producción exige ECG_Q_SNR_MIN sostenido). */
	const bool learning = rd.n <= ECG_R_LEARN_SAMPLES;
	const float snr = (rd.nrm > 0.0f && rd.spk > 0.0f) ? rd.spk / rd.nrm : 0.0f;

	atomic_set(&pub_snr_x10, (atomic_val_t)MIN(snr * 10.0f, 65535.0f));

	atomic_val_t f = 0;

	if (leadoff) {
		f |= BANCO_ECG_F_LEADOFF;
	}
	if (saturated) {
		f |= BANCO_ECG_F_SAT;
	}
	if (learning && !blank) {
		f |= BANCO_ECG_F_APRENDE;
	}
	if (!learning && !blank && snr < ECG_Q_SNR_MIN) {
		f |= BANCO_ECG_F_RUIDO;
	}
	if (step) {
		f |= BANCO_ECG_F_SALTO;
	}
	atomic_set(&pub_flags, f | (atomic_get(&pub_flags) & BANCO_ECG_F_SALTO));
	return beat;
}

void banco_ecg_status(banco_wr_t *w)
{
	banco_ecg_t s = { 0 };
	const bool activo = atomic_get(&pub_activo) != 0;

	s.activo = activo ? 1U : 0U;
	s.fc_lpm = activo ? (uint16_t)atomic_get(&pub_bpm) : 0U;
	s.latidos = (uint32_t)atomic_get(&pub_beats);
	s.rr_ms = (uint16_t)MIN((uint32_t)atomic_get(&pub_rr_ms), 0xFFFFU);
	s.rechazos = (uint16_t)MIN((uint32_t)atomic_get(&pub_rechazos), 0xFFFFU);
	s.snr_x10 = (uint16_t)atomic_get(&pub_snr_x10);
	s.amp_uv = (uint32_t)atomic_get(&pub_amp_uv);
	s.flags = (uint8_t)atomic_get(&pub_flags);
	(void)atomic_and(&pub_flags, ~BANCO_ECG_F_SALTO);   /* el salto se informa una vez */

	uint8_t est = BANCO_EST_APAGADA;
	uint16_t ind = 0U;

	if (activo) {
		if (s.flags & (BANCO_ECG_F_LEADOFF | BANCO_ECG_F_SAT | BANCO_ECG_F_RUIDO)) {
			est = BANCO_EST_FALLA;
		} else if (s.fc_lpm != 0U) {
			est = BANCO_EST_OK;
		} else {
			est = BANCO_EST_EN_CURSO;
		}
		if (s.flags & BANCO_ECG_F_LEADOFF) {
			ind |= BANCO_IND_ECG_LEADOFF;
		}
		if (s.flags & BANCO_ECG_F_SAT) {
			ind |= BANCO_IND_ECG_SAT;
		}
		if (s.flags & BANCO_ECG_F_RUIDO) {
			ind |= BANCO_IND_ECG_RUIDO;
		}
	}
	s.estado = est;
	s.ind = ind;
	banco_enc_ecg(w, &s);
}
