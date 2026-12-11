#include "ecg_analysis.h"
#include "saadc_stream.h"
#include "telemetry.h"
#include "alarm_manager.h"
#include "nvs_thresholds.h"
#include "filters.h"
#include "rtc_time.h"
#include "state_machine.h"
#include "storage_sd.h"
#include "sd_format.h"
#include "watchdog.h"
#include "app_config.h"
#include "diag.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <math.h>
#include <string.h>

LOG_MODULE_REGISTER(ecg_analysis, LOG_LEVEL_INF);

/* ------------------------------------------------------------------------
 *  Hilo de Análisis (PRIO_ANALYSIS_THREAD): CONSUMIDOR de los buffers que el
 *  hardware llena solo (saadc_stream.c: TIMER3 -> PPI -> SAADC -> EasyDMA).
 *  No hay k_timer ni adc_read(): el hilo duerme en saadc_stream_get_batch()
 *  y se despierta una vez por buffer completo (50 muestras = 200 ms en modo
 *  solo ECG; 5 tramas = 20 ms en modo ECG + NIBP).
 *
 *  Por cada buffer:
 *    1) copia local de los datos y verificación de que el hardware no los
 *       reutilizó mientras el hilo estaba ocupado (saadc_stream_batch_valid);
 *    2) si trae canales de presión, publica UNA muestra de 50 Hz hacia el
 *       Hilo de Control NIBP (saadc_stream_publish_nibp);
 *    3) procesa cada muestra de ECG: integridad de la señal (electrodo suelto, saturación,
 *       saltos bruscos), RAMA DE DETECCIÓN (notch 50/100 Hz + pasaaltos 7 Hz + FIR pasabajos de 50
 *       coeficientes: onda R, FC y calidad de señal), RAMA DE TELEMETRÍA (pasaaltos 0.5 Hz + FIR
 *       40 Hz: lo que grafica el Nodo), Fast_Telemetry y cola hacia la SD.
 * ------------------------------------------------------------------------ */
#define ECG_STACK_SIZE 2560
K_THREAD_STACK_DEFINE(ecg_stack, ECG_STACK_SIZE);
static struct k_thread ecg_tid;

/* Espera máxima de un buffer: el mayor es de 200 ms, así que 500 ms sin
 * buffers con el SAADC "en marcha" indica falla del hardware de muestreo. */
#define ECG_BATCH_WAIT_MS   500

/* Mayor cantidad de palabras int16 de un buffer (1 canal x 50 o 3 canales x 5). */
#define ECG_LOCAL_WORDS     MAX(SAADC_ECG_FRAMES_PER_BUF, 3 * SAADC_NIBP_DECIMATION)

/* ---- Cadena de filtrado del ECG (parámetros en app_config.h, sección 7) ----
 *   crudo -> notch(es) 50/100 Hz -> pasaaltos 2º orden 7 Hz -> FIR pasabajos (50 coeficientes)
 * Coeficientes: se calculan una vez en ecg_analysis_init(). Al iniciar cada sesión solo se marca
 * `primed = false`; con la primera muestra el estado de TODAS las etapas se lleva al régimen
 * permanente de esa entrada, así no hay transitorio de arranque (ni un pico falso de onda R). */
BUILD_ASSERT(ECG_NOTCH_SECTIONS >= 1, "ECG: al menos un notch");
BUILD_ASSERT((int)((float)ECG_NOTCH_SECTIONS * ECG_NOTCH_F0_HZ) * 2 < ECG_SAMPLE_RATE_HZ,
	     "ECG: el último armónico del notch debe quedar bajo Nyquist");
BUILD_ASSERT(ECG_R_PEAK_WINDOW_SAMPLES >= 2 && ECG_R_PEAK_WINDOW_SAMPLES < ECG_R_WAVE_REFRACTORY_SAMPLES,
	     "ECG: la ventana de pico debe ser < refractario");
BUILD_ASSERT(ECG_HR_MEDIAN_BEATS >= 3 && ECG_HR_MEDIAN_BEATS <= 9, "ECG: ECG_HR_MEDIAN_BEATS en [3, 9]");
BUILD_ASSERT(ECG_FIR_LP_TAPS >= 3 && ECG_FIR_LP_TAPS <= FIR_LP_MAX_TAPS,
	     "ECG: ECG_FIR_LP_TAPS fuera de rango (FIR_LP_MAX_TAPS en filters.h)");

typedef struct {
	/* Rama de DETECCIÓN (7-25 Hz): alimenta el detector de R, la FC y la métrica de calidad. */
	biquad_t      notch[ECG_NOTCH_SECTIONS];
	biquad_t      hp;
	fir_lowpass_t lp;
	/* Rama de TELEMETRÍA (0.5-40 Hz): ECG con ondas P/T y segmento ST sin deformar, para el dashboard. */
	biquad_t      disp_hp;
	fir_lowpass_t disp_lp;
	float         disp_dc;      /* nivel de la primera muestra: se resta para no cargar el biquad de 0.5 Hz con el DC */
	bool          primed;
} ecg_chain_t;

static ecg_chain_t ecg_chain;

/* Butterworth: Q = 1/sqrt(2) */
#define ECG_HP_Q  0.70710678f

/* Calcula los coeficientes de toda la cadena. 0 = ok. */
static int ecg_chain_design(void)
{
	int rc = 0;

	for (int k = 0; k < ECG_NOTCH_SECTIONS; k++) {
		rc |= biquad_notch_init(&ecg_chain.notch[k], (float)(k + 1) * ECG_NOTCH_F0_HZ,
					ECG_NOTCH_Q, (float)ECG_SAMPLE_RATE_HZ);
	}
	rc |= biquad_highpass_init(&ecg_chain.hp, ECG_HP_CUTOFF_HZ, ECG_HP_Q,
				   (float)ECG_SAMPLE_RATE_HZ);
	rc |= fir_lowpass_init(&ecg_chain.lp, ECG_FIR_LP_TAPS, ECG_FIR_LP_CUTOFF_HZ,
			       (float)ECG_SAMPLE_RATE_HZ);
	rc |= biquad_highpass_init(&ecg_chain.disp_hp, ECG_DISP_HP_CUTOFF_HZ, ECG_HP_Q,
				   (float)ECG_SAMPLE_RATE_HZ);
	rc |= fir_lowpass_init(&ecg_chain.disp_lp, ECG_DISP_FIR_TAPS, ECG_DISP_FIR_CUTOFF_HZ,
			       (float)ECG_SAMPLE_RATE_HZ);
	ecg_chain.primed = false;
	return rc;
}

/* Descarta el estado de la sesión anterior (los coeficientes se conservan). */
static void ecg_chain_reset(void)
{
	ecg_chain.primed = false;
}

/* Aplica las dos ramas a la muestra cruda x. Devuelve la salida de DETECCIÓN (centrada en 0) y, por
 * *disp, la de TELEMETRÍA (centrada en 0). */
static float ecg_chain_apply(float x, float *disp)
{
	if (!ecg_chain.primed) {
		/* Régimen permanente para entrada constante x: notch (ganancia DC 1) devuelve x, el
		 * pasaaltos devuelve ~0 y el FIR se llena con esa salida -> salida inicial ~0. */
		float v = x;

		for (int k = 0; k < ECG_NOTCH_SECTIONS; k++) {
			v = biquad_prime(&ecg_chain.notch[k], v);
		}
		v = biquad_prime(&ecg_chain.hp, v);
		fir_lowpass_prime(&ecg_chain.lp, v);
		/* Rama de telemetría: entrada = x - x0 (constante 0 en el arranque), estado en reposo. */
		ecg_chain.disp_dc = x;
		(void)biquad_prime(&ecg_chain.disp_hp, 0.0f);
		fir_lowpass_prime(&ecg_chain.disp_lp, 0.0f);
		ecg_chain.primed = true;
	}

	*disp = fir_lowpass_apply(&ecg_chain.disp_lp,
				  biquad_apply(&ecg_chain.disp_hp, x - ecg_chain.disp_dc));

	float v = x;

	for (int k = 0; k < ECG_NOTCH_SECTIONS; k++) {
		v = biquad_apply(&ecg_chain.notch[k], v);
	}
	v = biquad_apply(&ecg_chain.hp, v);
	return fir_lowpass_apply(&ecg_chain.lp, v);
}

/* Estado del detector de onda R y del estimador de FC (ver detect_r_wave / hr_on_beat) */
static struct {
	float    prev;          /* muestra filtrada anterior */
	bool     have_prev;
	uint32_t n;             /* muestras vistas desde el inicio de la sesión (fase de aprendizaje) */
	float    max_d;         /* mayor derivada durante el aprendizaje */
	float    spk;           /* promedio móvil del pico de derivada de los QRS (0 = desconocido) */
	float    nrm;           /* promedio móvil de |derivada| ENTRE latidos (piso de ruido) */
	uint32_t since;         /* muestras desde el último cruce de umbral (NR) */
	uint32_t miss;          /* muestras seguidas sin latido (búsqueda hacia atrás) */
	uint16_t win;           /* muestras que faltan de la ventana de pico (0 = fuera de ventana) */
	float    peak;          /* mayor derivada dentro de la ventana */
	uint32_t cross_nr;      /* intervalo (muestras) entre el cruce anterior y el de este latido */
} rdet;

/* Saturación del ADC / de la salida del AD8232 (ECG-5: sostenida > 500 ms).
 * Margen de ECG_SAT_MARGIN_MV a cada riel: la salida del AD8232 no llega al riel (queda a decenas de mV), así que con
 * un margen chico (decenas de mV) la saturación real nunca se detectaría.
 * Una muestra en la zona de saturación NO basta: un QRS alto puede tocar el tope 10-30 ms en cada latido. Solo se
 * considera saturación (y se blanquea el análisis) cuando dura ECG_SAT_BLANK_MS seguidos; la alarma, a los 500 ms. */
#define ADC_SATURATION_MARGIN     ((ECG_SAT_MARGIN_MV * (ADC_MAX_CODE + 1)) / ADC_FULL_SCALE_MV)
#define ADC_SATURATION_SAMPLES    (ECG_SAMPLE_RATE_HZ / 2) /* 500 ms a 250 Hz */
#define SAT_BLANK_SAMPLES         ((ECG_SAT_BLANK_MS * ECG_SAMPLE_RATE_HZ) / 1000)
#define LEAD_GRACE_SAMPLES        ((ECG_Q_LEAD_GRACE_MS * ECG_SAMPLE_RATE_HZ) / 1000)
static uint32_t lead_ok_run;   /* muestras seguidas con electrodos conectados (gracia tras reconectar) */
/* Umbral superior sobre el código máximo ALCANZABLE con el VDD real (ADC_REACHABLE_MAX_CODE), no
 * sobre el fondo de escala de 3.6 V, que un pin alimentado a VDD nunca alcanza. El umbral inferior
 * (cerca de 0 V) sí es alcanzable. TODO-CONFIRM con una captura cruda: la salida del AD8232 puede
 * saturar algo antes del riel; si es así, subir ADC_SATURATION_MARGIN o restar ese margen aquí. */
#define ADC_SATURATION_LOW_CODE   ADC_SATURATION_MARGIN
#define ADC_SATURATION_HIGH_CODE  (ADC_REACHABLE_MAX_CODE - ADC_SATURATION_MARGIN)
static uint32_t saturation_run_count;

/* Mala calidad de señal por ruido sostenido: métrica de ventana spk/nrm del detector con un
 * acumulador con fuga (criterio y constantes en app_config.h, "Alarma 0x12 por ruido"). */
#define NOISE_WINDOW_SAMPLES      (ECG_Q_NOISE_WINDOW_S * ECG_SAMPLE_RATE_HZ)
#define NOISE_CLEAR_LEVEL         (NOISE_WINDOW_SAMPLES - ECG_Q_CLEAR_S * ECG_SAMPLE_RATE_HZ)
#define NOISE_HOLD_SAMPLES        ((ECG_Q_HOLD_MS * ECG_SAMPLE_RATE_HZ) / 1000)
static int32_t  noise_acc;          /* 0..NOISE_WINDOW_SAMPLES; sube con ruido, baja con señal sana */
static uint32_t noise_hold;         /* muestras que quedan de retención tras un salto brusco o una saturación */
static bool     noise_alarm;        /* la alarma 0x12 por ruido está levantada */
static bool     noisy_now;          /* última muestra juzgada como ruidosa (solo diagnóstico) */

/* Buffer local para acumular ECG_SAMPLES_PER_PACKET muestras antes de
 * exponerlas a g_telemetry.ecg_fifo (evita tomar el mutex por muestra). */
static uint16_t local_packet_buf[ECG_SAMPLES_PER_PACKET];
static size_t   local_packet_idx;

/* Bloque de muestras CRUDAS hacia la SD: se encola un ítem por ECG_SAMPLES_PER_PACKET muestras, con el
 * índice de la primera (desde el inicio de la sesión). El índice avanza aunque la cola esté llena:
 * un salto de índice en el archivo mide exactamente cuántas muestras faltan. */
static uint16_t raw_blk_s[STORAGE_ECG_BLOCK_MAX];   /* código ADC crudo */
static uint8_t  raw_blk_n;
static uint8_t  raw_blk_flags;   /* SD_FLAG_* del bloque */
static uint32_t raw_blk_t;       /* hora (RTC) de la primera muestra */
static uint32_t raw_blk_idx;     /* índice de la primera muestra */
static uint32_t sample_idx;
static uint8_t  batch_flags;   /* SD_FLAG_* del buffer en proceso (estabilización, hora inválida) */

/* true mientras el muestreo por hardware (TIMER3 + PPI + SAADC) está armado
 * (ver ecg_analysis_start/stop). Distingue "inactivo a propósito" (Reposo/
 * Apagado Seguro) de "el SAADC dejó de entregar buffers" (falla). */
static volatile bool ecg_running;
static int64_t ecg_start_ms;   /* k_uptime en ecg_analysis_start (ver el hilo: espera de buffers) */

static bool     have_prev_r;   /* ya hubo una R previa (NR válido desde la 2ª) */

/* Estimador de FC: mediana de los últimos ECG_HR_MEDIAN_BEATS intervalos R-R válidos. */
static uint32_t rr_buf[ECG_HR_MEDIAN_BEATS];
static uint8_t  rr_count;
static uint8_t  rr_outlier_run;
static uint8_t  tachy_run;      /* latidos seguidos con FC sobre el umbral de taquicardia */
static uint8_t  brady_run;      /* latidos seguidos con FC bajo el umbral de bradicardia */

#ifdef CONFIG_HOLTER_DIAG
/* Contadores solo para el diagnóstico (diag.c): no intervienen en la detección. */
static uint32_t diag_n;            /* muestras procesadas en la sesión */
static uint32_t diag_beats;        /* latidos detectados */
static uint32_t diag_rr_reject;    /* R-R descartados por la compuerta de mediana */
static uint32_t diag_rng_reject;   /* FC descartadas por rango */
#endif

/* Latidos consecutivos que equivalen a `seconds` con la FC en el umbral: N = segundos x umbral / 60,
 * redondeado hacia arriba y con un mínimo (ver ECG_TACHY_SUSTAIN_S en app_config.h). */
static uint8_t sustain_beats(float threshold_bpm, uint32_t seconds)
{
	float n = ceilf((float)seconds * threshold_bpm / 60.0f);

	if (n < (float)ECG_HR_ALARM_MIN_BEATS) {
		n = (float)ECG_HR_ALARM_MIN_BEATS;
	}
	if (n > (float)UINT8_MAX) {
		n = (float)UINT8_MAX;
	}
	return (uint8_t)n;
}

static void hr_reset_history(void)
{
	rr_count = 0;
	rr_outlier_run = 0;
	tachy_run = 0;
	brady_run = 0;
}

/* Se perdió continuidad (buffer descartado, hueco): el R-R que cruza el hueco no vale. */
static void rr_history_break(void)
{
	have_prev_r = false;
	rr_count = 0;
	rr_outlier_run = 0;
}

/* Se perdió continuidad del muestreo (buffer descartado u hueco): el paquete Fast_Telemetry a medio
 * armar mezclaría muestras no contiguas. Se descarta y se adelanta el contador de secuencia, así el
 * Nodo ve un salto y corta la traza en vez de unirla sin aviso. Solo desde el hilo de Análisis. */
static void packet_break(void)
{
	local_packet_idx = 0;
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.ecg_seq++;
	k_mutex_unlock(&g_telemetry_mutex);
}

static void reset_r_wave_detector(void)
{
	memset(&rdet, 0, sizeof(rdet));
	rdet.nrm = ECG_R_WAVE_MIN_THRESHOLD / ECG_R_NOISE_K;
	rdet.since = ECG_R_WAVE_REFRACTORY_SAMPLES;
	have_prev_r = false;
	hr_reset_history();
}

/* ---- FC vigente ----
 * g_telemetry.heart_rate_bpm != 0 solo mientras hay una FC medida y vigente; 0 significa "sin FC"
 * (OLED "--", Slow_Telemetry en 0). Se publica con hr_publish() y se retira con hr_withdraw(). */
static volatile bool hr_published;   /* heart_rate_bpm != 0 */

static void hr_publish(uint16_t bpm)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.heart_rate_bpm = bpm;
	k_mutex_unlock(&g_telemetry_mutex);
	hr_published = (bpm != 0U);
}

/* Retira la FC publicada y da por terminadas las alarmas que dependen de ella: sin medición no hay
 * taquicardia ni bradicardia. Segura desde cualquier hilo (no toca el estado del detector). */
static void hr_withdraw(void)
{
	if (hr_published) {
		hr_publish(0U);
	}
	alarm_manager_clear(ALM_TAQUICARDIA);
	alarm_manager_clear(ALM_BRADICARDIA);
}

/* Solo desde el hilo de Análisis (o con el muestreo detenido): además de retirar la FC, descarta el
 * historial de R-R, de modo que la próxima FC se calcule solo con latidos nuevos. */
static void hr_invalidate(void)
{
	have_prev_r = false;
	hr_reset_history();
	hr_withdraw();
}

/* Integridad de la señal (ver ECG_STEP_BLANK_MV en app_config.h). Una señal inutilizable no debe
 * pasar por la cadena de filtros ni por el detector: su transitorio produciría latidos falsos. */
static int16_t prev_raw;
static bool    have_prev_raw;
static bool    signal_blanked;     /* electrodo suelto o ADC saturado en la muestra anterior */
static bool    leads_off_now;      /* electrodo suelto según el último buffer (lead_off.c) */

/* Reinicia filtros, detector y FC: la cadena se vuelve a llevar al régimen permanente con la
 * próxima muestra y el detector reaprende (ECG_R_LEARN_SAMPLES). */
static void signal_restart(void)
{
	ecg_chain_reset();
	reset_r_wave_detector();
	hr_invalidate();
}

/* Detección de onda R por derivada con umbral adaptativo al PICO del QRS.
 *
 *   d[n] = |x[n] - x[n-1]|                (x = señal filtrada)
 *
 *   1) Aprendizaje (ECG_R_LEARN_SAMPLES = 2 s): sin detecciones; absorbe el transitorio de
 *      arranque del analógico. Al terminar, spk = 0.5 * (mayor d visto).
 *   2) Umbral = max(piso, ECG_R_NOISE_K * nrm, ECG_R_THRESHOLD_FRAC * spk):
 *        nrm = promedio de |d| ENTRE latidos (fuera del refractario), recortado a 3*nrm+2 para
 *              que un QRS no lo contamine -> el umbral siempre queda muy sobre el ruido;
 *        spk = promedio de los picos de derivada de los QRS anteriores.
 *   3) d > umbral y >= REFRACTORIO desde el cruce anterior -> se abre una ventana de
 *      ECG_R_PEAK_WINDOW_SAMPLES muestras; al cerrarla se toma el PICO de d en la ventana, se
 *      actualiza spk con él (recortado a 2*spk, para que un artefacto no dispare el umbral) y
 *      recién entonces se informa el latido. NR = muestras entre CRUCES consecutivos (la
 *      ventana retrasa el aviso, no el intervalo).
 *   4) Sin latido por ECG_R_SEARCHBACK_SAMPLES (2 s) spk se divide por 2 cada 1 s, para
 *      recuperarse de una pérdida de amplitud (electrodo, artefacto inicial grande).
 *
 * El umbral se arma con el PICO de derivada de cada QRS (no con la primera muestra que lo cruza,
 * que en la subida es solo una fracción del pico), así no cae al piso tras cada latido. */
static bool detect_r_wave(float filtered_sample, uint32_t *nr_out)
{
	if (!rdet.have_prev) {
		rdet.prev = filtered_sample;
		rdet.have_prev = true;
		return false;
	}

	const float d = fabsf(filtered_sample - rdet.prev);

	rdet.prev = filtered_sample;
	rdet.n++;

	/* Piso de ruido: solo entre latidos, con recorte. */
	if (rdet.win == 0 && rdet.since >= ECG_R_WAVE_REFRACTORY_SAMPLES) {
		rdet.nrm += (fminf(d, 3.0f * rdet.nrm + 2.0f) - rdet.nrm) / 64.0f;
	}

	if (rdet.since < UINT32_MAX) {
		rdet.since++;
	}

	if (rdet.n <= ECG_R_LEARN_SAMPLES) {
		rdet.max_d = fmaxf(rdet.max_d, d);
		if (rdet.n == ECG_R_LEARN_SAMPLES) {
			rdet.spk = 0.5f * rdet.max_d;
		}
		return false;
	}

	if (rdet.win > 0) {                       /* dentro de la ventana de pico */
		rdet.peak = fmaxf(rdet.peak, d);
		if (--rdet.win == 0) {
			float pk = rdet.peak;

			if (rdet.spk > 0.0f) {
				pk = fminf(pk, 2.0f * rdet.spk);
				rdet.spk += ECG_R_SPK_ALPHA * (pk - rdet.spk);
			} else {
				rdet.spk = pk;
			}
			rdet.miss = 0;
			*nr_out = rdet.cross_nr;
			return true;
		}
		return false;
	}

	float thr = fmaxf(ECG_R_WAVE_MIN_THRESHOLD, ECG_R_NOISE_K * rdet.nrm);

	thr = fmaxf(thr, ECG_R_THRESHOLD_FRAC * rdet.spk);

	if (d > thr && rdet.since >= ECG_R_WAVE_REFRACTORY_SAMPLES) {
		rdet.cross_nr = rdet.since;       /* `since` ya incluye esta muestra */
		rdet.since = 0;
		rdet.win = ECG_R_PEAK_WINDOW_SAMPLES - 1U;
		rdet.peak = d;
		return false;
	}

	if (++rdet.miss >= ECG_R_SEARCHBACK_SAMPLES) {
		rdet.spk *= 0.5f;
		rdet.miss = ECG_R_SEARCHBACK_SAMPLES / 2U;
	}
	return false;
}

/* Mediana de los n intervalos R-R guardados (n <= ECG_HR_MEDIAN_BEATS). */
static float rr_median(void)
{
	uint32_t s[ECG_HR_MEDIAN_BEATS];

	memcpy(s, rr_buf, sizeof(uint32_t) * rr_count);
	for (uint8_t i = 1; i < rr_count; i++) {          /* inserción: n <= 9 */
		uint32_t v = s[i];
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

/* FC a partir del intervalo R-R `nr` (muestras entre R consecutivas; base de tiempo del
 * temporizador, no k_uptime: el jitter del hilo se colaba en la FC).
 *   - Un R-R incompatible con la mediana reciente (< ECG_RR_OUTLIER_LOW o > ECG_RR_OUTLIER_HIGH
 *     veces la mediana) es un latido espurio o perdido: se descarta. Si se repite
 *     ECG_RR_OUTLIER_RESET veces seguidas, el ritmo cambió de verdad: se reinicia el historial.
 *   - FC = 60*fs / mediana (ECG_HR_MEDIAN_BEATS R-R). No se publica hasta tener 3.
 *   - Las alarmas exigen una cuenta de latidos consecutivos más allá del umbral (sustain_beats():
 *     equivale a 30 s de taquicardia y 10 s de bradicardia con los umbrales por defecto): un solo
 *     R-R malo no levanta una alarma. Histéresis (ALARM_HYST_HR_BPM) para darlas por
 *     terminadas. */
static void hr_on_beat(uint32_t nr)
{
	if (rr_count >= 3) {
		const float med = rr_median();

		if ((float)nr < ECG_RR_OUTLIER_LOW * med || (float)nr > ECG_RR_OUTLIER_HIGH * med) {
			if (++rr_outlier_run < ECG_RR_OUTLIER_RESET) {
#ifdef CONFIG_HOLTER_DIAG
				diag_rr_reject++;
#endif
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
	if (rr_count < 3) {
		return;
	}

	const float hrf = (60.0f * (float)ECG_SAMPLE_RATE_HZ) / rr_median();

	if (hrf < (float)ECG_HR_MIN_BPM || hrf > (float)ECG_HR_MAX_BPM) {
#ifdef CONFIG_HOLTER_DIAG
		diag_rng_reject++;
#endif
		return;
	}

	if (!ecg_running) {
		return;   /* sesión detenida mientras se procesaba el último buffer */
	}
	hr_publish((uint16_t)(hrf + 0.5f));

	if (hrf > g_thresholds.hr_tachy_bpm) {
		if (tachy_run < UINT8_MAX) {
			tachy_run++;
		}
		if (tachy_run >= sustain_beats(g_thresholds.hr_tachy_bpm, ECG_TACHY_SUSTAIN_S)) {
			alarm_manager_raise(ALM_TAQUICARDIA);
		}
	} else {
		tachy_run = 0;
		if (hrf <= g_thresholds.hr_tachy_bpm - ALARM_HYST_HR_BPM) {
			alarm_manager_clear(ALM_TAQUICARDIA);
		}
	}
	if (hrf < g_thresholds.hr_brady_bpm) {
		if (brady_run < UINT8_MAX) {
			brady_run++;
		}
		if (brady_run >= sustain_beats(g_thresholds.hr_brady_bpm, ECG_BRADY_SUSTAIN_S)) {
			alarm_manager_raise(ALM_BRADICARDIA);
		}
	} else {
		brady_run = 0;
		if (hrf >= g_thresholds.hr_brady_bpm + ALARM_HYST_HR_BPM) {
			alarm_manager_clear(ALM_BRADICARDIA);
		}
	}
}

#ifdef CONFIG_HOLTER_DIAG
/* Publica ~1 vez por segundo el estado interno del detector de producción a diag.c. */
static void diag_publish_prod(void)
{
	diag_ecg_prod_t p = {0};
	float thr = fmaxf(ECG_R_WAVE_MIN_THRESHOLD, ECG_R_NOISE_K * rdet.nrm);

	thr = fmaxf(thr, ECG_R_THRESHOLD_FRAC * rdet.spk);
	p.hr = g_telemetry.heart_rate_bpm;
	p.electrode = g_telemetry.electrode_status;
	p.learning = rdet.n <= ECG_R_LEARN_SAMPLES ? 1U : 0U;
	p.spk = (int32_t)rdet.spk;
	p.nrm_x100 = (int32_t)(rdet.nrm * 100.0f);
	p.thr_x10 = (int32_t)(thr * 10.0f);
	p.beats = diag_beats;
	p.rr_reject = diag_rr_reject;
	p.rng_reject = diag_rng_reject;
	p.rr_count = rr_count;
	p.since = rdet.since;
	p.sat_run = saturation_run_count;
	p.noise_run = (uint32_t)noise_acc;
	diag_ecg_prod(&p);
}
#endif

static void process_one_sample(int16_t raw_in, uint32_t timestamp)
{
	/* El análisis trabaja sobre el código ACOTADO a 0..ADC_MAX_CODE, el mismo que se guarda en la SD: así el
	 * Nodo replica el detector bit a bit desde el registro (un código negativo es ruido cerca de 0 V). */
	const int16_t raw = (int16_t)CLAMP((int32_t)raw_in, 0, ADC_MAX_CODE);

	/* ---- ECG-5: detección de saturación sostenida del ADC ---- */
	const int32_t max_code = ADC_MAX_CODE;
	const bool in_sat_zone = (raw <= ADC_SATURATION_LOW_CODE || raw >= ADC_SATURATION_HIGH_CODE);

	if (in_sat_zone) {
		saturation_run_count++;
	} else {
		saturation_run_count = 0;
	}
	/* Saturación de verdad: sostenida, no el pico de un QRS alto. */
	const bool saturated = saturation_run_count >= SAT_BLANK_SAMPLES;

	/* Con el electrodo suelto la salida del AD8232 se va al riel: eso ya es la alarma 0x10, no 0x12. Tras
	 * reconectar, el AD8232 tarda en volver al centro: ECG_Q_LEAD_GRACE_MS sin juzgar la calidad. */
	if (leads_off_now) {
		lead_ok_run = 0;
	} else if (lead_ok_run < LEAD_GRACE_SAMPLES) {
		lead_ok_run++;
	}
	const bool judge_quality = !leads_off_now && lead_ok_run >= LEAD_GRACE_SAMPLES;

	if (saturation_run_count == ADC_SATURATION_SAMPLES && judge_quality) { /* flanco: una sola vez por evento */
		alarm_manager_raise_src(ALM_MALA_CALIDAD, ALM_SRC_ECG);
		LOG_WRN("ECG: saturación del ADC sostenida > 500 ms");
	}

	/* ---- Integridad de la señal. Electrodo suelto o ADC saturado: se bloquea el análisis (se
	 * reinicia una vez al entrar y otra al salir). Salto brusco entre muestras: se reinicia en esa
	 * misma muestra y el análisis continúa sobre el nuevo nivel. ---- */
	const bool blank = leads_off_now || saturated;
	bool step_restart = false;   /* reinicio por salto brusco (no por lead-off/saturación) */

	if (blank) {
		if (!signal_blanked) {
			signal_restart();
		}
	} else if (signal_blanked) {
		signal_restart();
	} else if (have_prev_raw) {
		int32_t step = (int32_t)raw - (int32_t)prev_raw;

		if (step < 0) {
			step = -step;
		}
		if (step > ECG_STEP_BLANK_CODES) {
			signal_restart();
			step_restart = true;
		}
	}
	signal_blanked = blank;
	prev_raw = raw;
	have_prev_raw = true;

	/* ---- Dos ramas de filtrado sobre la misma muestra cruda:
	 *   detección  : notch 50/100 Hz -> pasaaltos 7 Hz -> FIR 25 Hz (centrada en 0, retardo ~98 ms);
	 *                la usan el detector de R, la FC y la métrica de calidad.
	 *   telemetría : pasaaltos 0.5 Hz -> FIR 40 Hz: ECG con ondas P/T y ST para el dashboard. ---- */
	float filtered_disp;
	float filtered = ecg_chain_apply((float)raw, &filtered_disp);

	diag_ecg_sample(raw, filtered,
			(uint8_t)((saturated ? DIAG_ECG_F_SAT : 0) | (noisy_now ? DIAG_ECG_F_NOISE : 0)));

	/* ---- Detección de onda R + frecuencia cardíaca (mediana de R-R, ver hr_on_beat) ---- */
	uint32_t nr = 0;
	bool beat_here = false;

	if (!blank && detect_r_wave(filtered, &nr)) {
		beat_here = true;
#ifdef CONFIG_HOLTER_DIAG
		diag_beats++;
#endif
		if (have_prev_r && nr > 0) {
			hr_on_beat(nr);
		}
		diag_ecg_beat(nr, g_telemetry.heart_rate_bpm);
		have_prev_r = true;
	}

	/* ---- Mala calidad de señal por ruido (alarma 0x12): métrica de VENTANA sobre lo que ya midió el
	 * detector, no sobre una muestra. spk = pico medio de derivada de los QRS; nrm = |derivada| media
	 * entre latidos. Si spk < ECG_Q_SNR_MIN * nrm ningún QRS sobresale del ruido (la FC ya no es
	 * confiable). Acumulador con fuga: una sola muestra buena no reinicia la cuenta.
	 *   - electrodo suelto: congelado; tiene su propia alarma (0x10).
	 *   - muestra saturada o salto brusco: cuentan como ruidosos ECG_Q_HOLD_MS (el tiempo que el detector
	 *     tarda en reaprender). Una interferencia que recorta el ADC solo en los picos no llega a los
	 *     500 ms seguidos de la alarma de saturación, pero reinicia el detector en cada recorte y
	 *     spk/nrm nunca llega a medirse; con ruido fuerte pasa lo mismo con los saltos.
	 *   - aprendizaje del detector tras un reinicio sin esos eventos: congelado (no hay spk/nrm). ---- */
	if (judge_quality && (step_restart || saturation_run_count == SAT_BLANK_SAMPLES)) {
		noise_hold = NOISE_HOLD_SAMPLES;
	}
	if (!judge_quality) {
		noisy_now = false;
		noise_hold = 0;
	} else if (saturated || noise_hold > 0U) {
		if (noise_hold > 0U) {
			noise_hold--;
		}
		noisy_now = true;
		if (noise_acc < (int32_t)NOISE_WINDOW_SAMPLES) {
			noise_acc++;
		}
	} else if (rdet.n > ECG_R_LEARN_SAMPLES) {
		noisy_now = (rdet.nrm > ECG_Q_NRM_MIN) && (rdet.spk < ECG_Q_SNR_MIN * rdet.nrm);
		if (noisy_now) {
			if (noise_acc < (int32_t)NOISE_WINDOW_SAMPLES) {
				noise_acc++;
			}
		} else if (noise_acc > 0) {
			noise_acc--;
		}
	}
	if (!noise_alarm && noise_acc >= (int32_t)NOISE_WINDOW_SAMPLES) {
		noise_alarm = true;
		alarm_manager_raise_src(ALM_MALA_CALIDAD, ALM_SRC_ECG);
		LOG_WRN("ECG: mala calidad de señal (ruido sostenido %d s)", ECG_Q_NOISE_WINDOW_S);
	} else if (noise_alarm && noise_acc <= (int32_t)NOISE_CLEAR_LEVEL) {
		noise_alarm = false;
		if (!saturated) {   /* la saturación sostiene la alarma por su cuenta */
			alarm_manager_clear_src(ALM_MALA_CALIDAD, ALM_SRC_ECG);   /* NIBP puede seguir sosteniéndola */
		}
	}

	/* La alarma 0x12 por saturación se limpia tras ECG_Q_CLEAR_S de señal sana (sin saturar ni ruido). */
	static uint32_t quality_ok_run;

	if (!saturated && !noise_alarm) {
		if (++quality_ok_run == (uint32_t)(ECG_Q_CLEAR_S * ECG_SAMPLE_RATE_HZ)) {
			alarm_manager_clear_src(ALM_MALA_CALIDAD, ALM_SRC_ECG);   /* NIBP puede seguir sosteniéndola */
		}
	} else {
		quality_ok_run = 0;
	}

	/* Sin latidos por ECG_HR_STALE_MS la FC deja de ser vigente. */
	if (hr_published && rdet.since >= ECG_HR_STALE_SAMPLES) {
		hr_invalidate();
	}

#ifdef CONFIG_HOLTER_DIAG
	if (++diag_n % ECG_SAMPLE_RATE_HZ == 0U) {
		diag_publish_prod();
	}
#endif

	/* ---- Acumula en el paquete Fast_Telemetry (50 muestras -> 5 Hz) ----
	 * Va la rama de TELEMETRÍA (0.5-40 Hz), no la de detección. Su salida está centrada en 0: se le
	 * suma la mitad de escala para que la mitad negativa no se recorte al pasar a uint16. */
	uint16_t sample_u16 = (uint16_t)CLAMP((int32_t)lrintf(filtered_disp) + ECG_TELEMETRY_OFFSET_CODE,
					      0, max_code);

	local_packet_buf[local_packet_idx++] = sample_u16;
	if (local_packet_idx >= ECG_SAMPLES_PER_PACKET) {
#ifdef CONFIG_HOLTER_DIAG
		const uint32_t mtx_t0 = diag_cyc();
#endif
		k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
#ifdef CONFIG_HOLTER_DIAG
		diag_ecg_mutex_wait(diag_cyc() - mtx_t0);
#endif
		memcpy(g_telemetry.ecg_fifo, local_packet_buf, sizeof(local_packet_buf));
		g_telemetry.ecg_seq++;
		k_mutex_unlock(&g_telemetry_mutex);

		diag_ecg_packet_ready();
		k_sem_give(&g_ecg_packet_ready_sem);
		local_packet_idx = 0;
	}

	/* ---- Acumula la muestra CRUDA (código ADC) en el bloque hacia la SD. El filtrado de fase cero y
	 * la CNN son OFFLINE y necesitan la señal sin procesar, nunca la filtrada online. Al completar el
	 * bloque se encola sin bloquear: si la cola está llena el bloque se pierde para la SD (no afecta el
	 * análisis ni el envío BLE) y el salto de índice lo deja a la vista. ---- */
	if (raw_blk_n == 0U) {
		raw_blk_flags = 0;
		raw_blk_t = timestamp;
		raw_blk_idx = sample_idx;
	}
	raw_blk_flags |= batch_flags | (leads_off_now ? SD_FLAG_LEADOFF : 0U);
	/* Muestra de la SD (formato v4): código + latido informado aquí + electrodo suelto (sd_format.h). */
	raw_blk_s[raw_blk_n++] = (uint16_t)((uint16_t)raw | (beat_here ? SDF_ECG_RMARK : 0U) |
					    (leads_off_now ? SDF_ECG_LEADOFF : 0U));
	sample_idx++;
	/* El bloque se cierra al llenarse O al llegar a un múltiplo de ECG_SAMPLES_PER_PACKET del índice: tras
	 * un hueco (bloque parcial) el siguiente bloque puede empezar desalineado, y así ninguno cruza el
	 * límite de 250 muestras de una trama de la SD. Sin huecos, ambas condiciones coinciden. */
	if (raw_blk_n >= ECG_SAMPLES_PER_PACKET || (sample_idx % ECG_SAMPLES_PER_PACKET) == 0U) {
		/* Con la SD desactivada o sin sesión grabando, descarta el bloque. */
		(void)storage_put_ecg(raw_blk_t, raw_blk_idx, raw_blk_flags, raw_blk_s, raw_blk_n);
		raw_blk_n = 0;
	}
}

/* Continuidad de la secuencia de buffers. Se reinicia con cada sesión: saadc_stream_start() pone
 * su contador en 0, y si aquí quedara el último nº de la sesión anterior el primer buffer nuevo
 * se reportaría como "faltan 4294965644 buffer(es)" (resta sin signo). */
static uint32_t last_seq;
static bool     have_seq;

/* Procesa un buffer completo del SAADC. Devuelve false si se descartó. */
static bool process_batch(const saadc_batch_t *b)
{
	int16_t local[ECG_LOCAL_WORDS];
	const uint32_t words = (uint32_t)b->nch * b->frames;

	if (words > ARRAY_SIZE(local)) {
		LOG_ERR("ECG: buffer de %u palabras excede el local (%u)", words,
			(unsigned)ARRAY_SIZE(local));
		return false;
	}

	/* Copia local (<= 100 B) y recién después se comprueba que el hardware no
	 * haya vuelto a escribir ese buffer: así los datos que se procesan son
	 * consistentes aunque este hilo llegue tarde. */
	memcpy(local, b->data, words * sizeof(int16_t));
	if (!saadc_stream_batch_valid(b)) {
		LOG_WRN("ECG: buffer %u sobrescrito por el hardware (hilo atrasado): descartado",
			b->seq);
		rr_history_break();   /* se perdió continuidad: NR ya no es confiable */
		packet_break();
		have_seq = false;
		diag_ecg_skip(b->frames);
		return false;
	}

	/* Huecos en la secuencia (cola llena en la ISR): el intervalo entre R que
	 * cruza el hueco no vale para la FC. */
	if (have_seq && b->seq != last_seq + 1U) {
		LOG_WRN("ECG: faltan %u buffer(es) antes del %u", b->seq - last_seq - 1U, b->seq);
		rr_history_break();
		packet_break();
		diag_ecg_skip((b->seq - last_seq - 1U) * b->frames);
	}
	last_seq = b->seq;
	have_seq = true;

	/* Presión: la muestra de 50 Hz sale del promedio de las tramas del buffer.
	 * Se publica primero (es lo más sensible a latencia para el lazo NIBP). */
	if (b->nch == 3U) {
		saadc_batch_t lb = *b;

		lb.data = local;
		saadc_stream_publish_nibp(&lb);
	}

	/* Un solo timestamp por buffer (resolución de 1 s de todos modos) y una
	 * sola lectura de la caché del RTC en vez de una por muestra. */
	const uint32_t ts = rtc_time_now_unix();

	/* Estado de electrodos (lo mantiene lead_off.c con antirrebote): se lee una vez por buffer. */
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	leads_off_now = (g_telemetry.electrode_status != 0U);
	batch_flags = (g_telemetry.ecg_settling ? SD_FLAG_SETTLING : 0U) |
		      (g_telemetry.time_programmed ? 0U : SD_FLAG_TIME_INVALID);
	k_mutex_unlock(&g_telemetry_mutex);

	/* Base de tiempo común con la presión (plan §4.5, paso 8): el índice de la muestra de ECG sale
	 * del idx0 del buffer (tramas de 250 Hz contadas por la ISR del SAADC), no de un contador local
	 * de muestras procesadas. Un buffer perdido deja un SALTO de índice (y la trama de la SD queda
	 * con 0xFFFF y la bandera de hueco) en vez de desfasar el ECG respecto de la presión. Si hay un
	 * bloque parcial de la SD y el índice no lo continúa, se cierra con las muestras que tiene para
	 * no mezclar muestras no contiguas en un mismo bloque. */
	if (raw_blk_n > 0U && b->idx0 != sample_idx) {
		(void)storage_put_ecg(raw_blk_t, raw_blk_idx, raw_blk_flags, raw_blk_s, raw_blk_n);
		raw_blk_n = 0;
	}
	sample_idx = b->idx0;

	for (uint8_t i = 0; i < b->frames; i++) {
		process_one_sample(local[(uint32_t)i * b->nch], ts);   /* canal 0 = ECG */
	}
	return true;
}

static void ecg_analysis_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	saadc_batch_t b;
	uint32_t misses = 0U;   /* esperas de ECG_BATCH_WAIT_MS seguidas sin buffer con el SAADC en marcha */

	for (;;) {
		int rc = saadc_stream_get_batch(&b, K_MSEC(ECG_BATCH_WAIT_MS));

		if (rc != 0 && ecg_running && saadc_stream_running() &&
		    k_uptime_get() - ecg_start_ms >= ECG_BATCH_WAIT_MS && ++misses >= 2U) {
			/* Auto-recuperación antes de que actúe el watchdog (3 s): 1 s sin buffers con el SAADC
			 * "en marcha" (HFXO, PPI o EasyDMA trabados). Se detiene y se vuelve a arrancar el muestreo
			 * completo; si tampoco entrega, el checkpoint vence y el WDT reinicia. Un ciclo de
			 * presión en curso pierde sus muestras y lo aborta su propio control de muestras perdidas. */
			misses = 0U;
			LOG_ERR("ECG: SAADC sin buffers por %d ms: se reinicia el muestreo", 2 * ECG_BATCH_WAIT_MS);
			saadc_stream_stop();
			const int src = saadc_stream_start();

			if (src != 0) {
				LOG_ERR("ECG: el SAADC no volvió a arrancar (rc=%d)", src);
			}
			if (!ecg_running) {
				saadc_stream_stop();   /* la sesión se detuvo mientras se reiniciaba: no dejarlo encendido */
			}
			continue;
		}
		if (rc == 0) {
			misses = 0U;
		}

		if (rc != 0) {
			/* Sin buffers en 500 ms. Dos casos:
			 *  - sistema NO adquiriendo (Reposo/Apagado): normal; el
			 *    watchdog no exige este checkpoint, no hay nada que hacer.
			 *  - sistema adquiriendo pero el SAADC no entrega: falla de
			 *    hardware/arranque. Se reintenta el arranque y NO se marca
			 *    latido: si persiste, el WDT (checkpoint exigido) resetea. */
			if (!ecg_running) {
				watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_ANALYSIS);
			} else if (!saadc_stream_running()) {
				int src = saadc_stream_start();

				LOG_WRN("ECG: SAADC detenido en adquisición, reintento rc=%d", src);
			} else if (k_uptime_get() - ecg_start_ms >= ECG_BATCH_WAIT_MS) {
				/* El hilo llevaba esperando desde ANTES de arrancar la sesión: si el tiempo venció
				 * justo al iniciar, aún no pasaron 500 ms con el SAADC en marcha (falso error). */
				LOG_ERR("ECG: SAADC en marcha pero sin buffers > %d ms", ECG_BATCH_WAIT_MS);
			}
			continue;
		}

		/* "Marca latido" del watchdog: solo cuando llegó un buffer real, para
		 * que un muestreo de hardware colgado NO quede enmascarado. */
		watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_ANALYSIS);

		if (!state_machine_is_acquiring(state_machine_get())) {
			continue;   /* buffer residual de una sesión recién detenida */
		}

#ifdef CONFIG_HOLTER_DIAG
		const uint32_t d_start = diag_cyc();
#endif
		(void)process_batch(&b);
#ifdef CONFIG_HOLTER_DIAG
		diag_ecg_batch(b.isr_cyc, d_start, diag_cyc());
#endif
	}
}

void ecg_analysis_start(void)
{
	if (ecg_running) {
		return; /* idempotente */
	}

	/* Reinicia todo el estado dependiente de una sesión previa para que
	 * una nueva adquisición no arrastre el filtro, el umbral adaptativo
	 * de onda R, ni los contadores de saturación/ruido de la sesión
	 * anterior. Se hace ANTES de arrancar el hardware: hasta que llegue el
	 * primer buffer el hilo de Análisis no toca estas variables. */
	ecg_chain_reset();
	reset_r_wave_detector();
	hr_withdraw();
	have_seq = false;
	have_prev_raw = false;
	signal_blanked = false;
	leads_off_now = false;
	saturation_run_count = 0;
	lead_ok_run = 0;   /* gracia también al iniciar (además de la estabilización de 2 s) */
	noise_acc = 0;
	noise_hold = 0;
	noise_alarm = false;
	noisy_now = false;
	local_packet_idx = 0;
	raw_blk_n = 0;
	sample_idx = 0;
	batch_flags = 0;
#ifdef CONFIG_HOLTER_DIAG
	diag_n = 0;
	diag_beats = 0;
	diag_rr_reject = 0;
	diag_rng_reject = 0;
#endif
	diag_ecg_session_start();   /* antes de armar el hardware: aún no llegan buffers */

	/* Alimenta el checkpoint de inmediato: evita que el watchdog vea un
	 * timestamp añejo como "stale" antes de que llegue el primer buffer. */
	watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_ANALYSIS);

	ecg_start_ms = k_uptime_get();
	ecg_running = true;

	int rc = saadc_stream_start();

	if (rc != 0) {
		/* ecg_running queda en true a propósito: el hilo reintenta y, si el
		 * SAADC no arranca, el WDT resetea (ver ecg_analysis_thread). */
		LOG_ERR("ECG: no se pudo iniciar el SAADC (rc=%d)", rc);
		return;
	}

	LOG_INF("ECG: muestreo por PPI + EasyDMA iniciado (%d Hz, %u tramas/buffer)",
		ECG_SAMPLE_RATE_HZ, (unsigned)SAADC_ECG_FRAMES_PER_BUF);
}

void ecg_analysis_stop(void)
{
	if (!ecg_running) {
		return; /* idempotente */
	}

	ecg_running = false;
	saadc_stream_stop();   /* TIMER3 + PPI + SAADC detenidos, HFXO liberado */
	diag_ecg_session_stop();

	/* Sin sesión no hay medición: la FC y las alarmas que dependen de la señal se retiran. */
	hr_withdraw();
	alarm_manager_clear(ALM_MALA_CALIDAD);

	saadc_stream_stats_t st;

	saadc_stream_get_stats(&st);
	LOG_INF("ECG: muestreo detenido (buffers=%u descartados=%u overruns=%u; SAADC y "
		"TIMER3 apagados hasta la próxima adquisición)", st.batches, st.dropped, st.overruns);
}

void ecg_analysis_init(void)
{
	int rc = saadc_stream_init();

	if (rc != 0) {
		LOG_ERR("saadc_stream_init fallo rc=%d: sin adquisición de ECG/NIBP", rc);
		return;
	}

	if (ecg_chain_design() != 0) {
		LOG_ERR("ECG: parámetros de filtro inválidos (app_config.h): sin adquisición de ECG");
		return;
	}
	reset_r_wave_detector();

	/* El muestreo se deja SIN ARRANCAR a propósito: el sistema arranca en
	 * SYS_STATE_REPOSO. ecg_analysis_start() lo lanza cuando state_machine.c
	 * entra a un estado de adquisición activa. */
	k_thread_create(&ecg_tid, ecg_stack, ECG_STACK_SIZE,
			ecg_analysis_thread, NULL, NULL, NULL,
			PRIO_ANALYSIS_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&ecg_tid, "ecg_analysis");

	LOG_INF("ECG: análisis inicializado (%d Hz; notch %.0f Hz x%d Q=%.1f, pasaaltos 2º orden %.1f Hz, "
		"FIR pasabajos %d coef. %.1f Hz), muestreo en pausa hasta iniciar una sesión",
		ECG_SAMPLE_RATE_HZ, (double)ECG_NOTCH_F0_HZ, ECG_NOTCH_SECTIONS,
		(double)ECG_NOTCH_Q, (double)ECG_HP_CUTOFF_HZ, ECG_FIR_LP_TAPS,
		(double)ECG_FIR_LP_CUTOFF_HZ);
}
