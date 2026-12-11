#include "nibp_health.h"

#include <math.h>
#include <string.h>

/* ============================================================================
 *  nibp_health.c — Detector de fallas y memoria entre ciclos (Plan de cambios §4.7, paso 11).
 *  Funciones puras: sin Zephyr, sin app_config.h. Ver nibp_health.h para el contrato de cada monitor.
 * ============================================================================ */

static const char *const fault_names[NIBP_FAULT_COUNT] = {
	[NIBP_FAULT_NONE]               = "ninguna",
	[NIBP_FAULT_SENSOR_ZERO]        = "sensor: cero fuera de rango",
	[NIBP_FAULT_SENSOR_FROZEN]      = "sensor: senal congelada",
	[NIBP_FAULT_SENSOR_SATURATED]   = "sensor: saturado",
	[NIBP_FAULT_SENSOR_JUMP]        = "sensor: saltos imposibles",
	[NIBP_FAULT_PUMP_NO_ADVANCE]    = "bomba sin avance",
	[NIBP_FAULT_LEAK]               = "fuga",
	[NIBP_FAULT_VALVE_NO_RELEASE]   = "valvula no libera",
	[NIBP_FAULT_VALVE_NO_REGULATE]  = "valvula no regula",
};

const char *nibp_fault_str(nibp_fault_t f)
{
	if ((unsigned)f >= (unsigned)NIBP_FAULT_COUNT) {
		return "?";
	}
	return fault_names[f];
}

bool nibp_fault_is_sensor(nibp_fault_t f)
{
	return f >= NIBP_FAULT_SENSOR_ZERO && f <= NIBP_FAULT_SENSOR_JUMP;
}

static void info_set(nibp_fault_info_t *info, nibp_fault_t f, float a, float b, float c)
{
	if (info == NULL) {
		return;
	}
	info->fault = f;
	info->v[0] = a;
	info->v[1] = b;
	info->v[2] = c;
}

/* Segundos transcurridos entre dos idx0 (unidades de 250 Hz). Aritmética con signo: tolera el desbordamiento
 * de 32 bits y nunca devuelve negativo. */
static float idx_to_s(uint32_t idx, uint32_t t0, uint16_t idx_per_s)
{
	const int32_t d = (int32_t)(idx - t0);

	if (d <= 0 || idx_per_s == 0U) {
		return 0.0f;
	}
	return (float)d / (float)idx_per_s;
}

static uint16_t step_of(const nibp_health_params_t *p)
{
	if (p->sample_rate_hz == 0U) {
		return 1U;
	}
	const uint16_t s = (uint16_t)(p->idx_per_s / p->sample_rate_hz);

	return (s > 0U) ? s : 1U;
}

/* ============================================================================
 *  Ventana de regresión
 * ============================================================================ */
void nibp_win_init(nibp_win_t *w, uint16_t idx_step, uint16_t max_gap_samples)
{
	memset(w, 0, sizeof(*w));
	w->step = (idx_step > 0U) ? idx_step : 1U;
	w->max_gap = max_gap_samples;
}

void nibp_win_push(nibp_win_t *w, uint32_t idx0, float y)
{
	if (w->have) {
		const int32_t d = (int32_t)(idx0 - w->last_idx);

		if (d <= 0) {
			return;   /* repetida o retrocedida: se ignora */
		}
		const uint32_t steps = (uint32_t)d / w->step;

		/* `steps` pasos entre dos muestras = steps - 1 muestras perdidas. */
		if (steps > 1U && (steps - 1U) > w->max_gap) {
			w->gap = true;
		}
	} else {
		w->have = true;
		w->first_idx = idx0;
		w->y0 = y;
	}
	w->last_idx = idx0;

	/* x en muestras de 50 Hz (el tiempo real sale de idx0: una muestra perdida no sesga la pendiente);
	 * y respecto de la primera para no perder precisión en float. */
	const float x = (float)(idx0 - w->first_idx) / (float)w->step;
	const float yr = y - w->y0;

	w->n++;
	w->sx += x;
	w->sxx += x * x;
	w->sy += yr;
	w->sxy += x * yr;

	if (w->head_n < NIBP_WIN_AVG_N) {
		w->head_sum += y;
		w->head_n++;
	}
	w->tail[w->tail_pos] = y;
	w->tail_pos = (uint8_t)((w->tail_pos + 1U) % NIBP_WIN_AVG_N);
	if (w->tail_n < NIBP_WIN_AVG_N) {
		w->tail_n++;
	}
}

bool nibp_win_ok(const nibp_win_t *w, float expected_samples, float min_frac)
{
	if (!w->have || w->gap) {
		return false;
	}
	return (float)w->n >= min_frac * expected_samples;
}

float nibp_win_slope_per_s(const nibp_win_t *w, float fs_hz)
{
	if (w->n < 2U) {
		return 0.0f;
	}
	const float n = (float)w->n;
	const float den = n * w->sxx - w->sx * w->sx;

	if (den <= 0.0f) {
		return 0.0f;
	}
	const float per_sample = (n * w->sxy - w->sx * w->sy) / den;

	return per_sample * fs_hz;
}

float nibp_win_change(const nibp_win_t *w)
{
	if (w->head_n == 0U || w->tail_n == 0U) {
		return 0.0f;
	}
	float t = 0.0f;

	for (uint8_t i = 0; i < w->tail_n; i++) {
		t += w->tail[i];
	}
	return t / (float)w->tail_n - w->head_sum / (float)w->head_n;
}

/* ============================================================================
 *  Salud del sensor
 * ============================================================================ */
void nibp_sensor_mon_init(nibp_sensor_mon_t *m, const nibp_health_params_t *p)
{
	memset(m, 0, sizeof(*m));
	m->p = p;
}

void nibp_sensor_mon_arm(nibp_sensor_mon_t *m)
{
	m->armed = true;
	m->have_last = false;
	m->same_run = 0;
	m->sat_run = 0;
	m->jumps = 0;
	m->last_p = 0.0f;
}

nibp_fault_t nibp_sensor_mon_feed(nibp_sensor_mon_t *m, uint16_t dc, uint16_t ac, float p_mmhg,
				  bool contiguous, nibp_fault_info_t *info)
{
	const nibp_health_params_t *p = m->p;

	if (!m->armed) {
		return NIBP_FAULT_NONE;
	}

	/* Congelamiento: DC y AC idénticas (las dos a la vez; con la presión constante la AC sigue viva). */
	if (m->have_last && dc == m->last_dc && ac == m->last_ac) {
		m->same_run++;
	} else {
		m->same_run = 0;
	}

	/* Saturación sostenida de la DC. */
	if (dc >= p->dc_sat_code) {
		m->sat_run++;
	} else {
		m->sat_run = 0;
	}

	/* Saltos imposibles entre muestras consecutivas (no se comparan tras un hueco de idx0). */
	if (m->have_last && contiguous && fabsf(p_mmhg - m->last_p) > p->jump_mmhg) {
		if (m->jumps < UINT16_MAX) {
			m->jumps++;
		}
	}

	m->last_dc = dc;
	m->last_ac = ac;
	m->last_p = p_mmhg;
	m->have_last = true;

	if (m->same_run >= p->frozen_samples) {
		info_set(info, NIBP_FAULT_SENSOR_FROZEN, (float)m->same_run, (float)p->frozen_samples, (float)dc);
		return NIBP_FAULT_SENSOR_FROZEN;
	}
	if (m->sat_run >= p->sat_samples) {
		info_set(info, NIBP_FAULT_SENSOR_SATURATED, (float)m->sat_run, (float)p->sat_samples, (float)dc);
		return NIBP_FAULT_SENSOR_SATURATED;
	}
	if (m->jumps >= p->jump_count) {
		info_set(info, NIBP_FAULT_SENSOR_JUMP, (float)m->jumps, (float)p->jump_count, p_mmhg);
		return NIBP_FAULT_SENSOR_JUMP;
	}
	return NIBP_FAULT_NONE;
}

nibp_fault_t nibp_health_check_zero(const nibp_health_params_t *p, float zero_mmhg, nibp_fault_info_t *info)
{
	if (isnan(zero_mmhg) || fabsf(zero_mmhg) > p->zero_window_mmhg) {
		info_set(info, NIBP_FAULT_SENSOR_ZERO, zero_mmhg, p->zero_window_mmhg, 0.0f);
		return NIBP_FAULT_SENSOR_ZERO;
	}
	if (zero_mmhg < p->zero_floor_mmhg) {
		info_set(info, NIBP_FAULT_SENSOR_ZERO, zero_mmhg, p->zero_floor_mmhg, 0.0f);
		return NIBP_FAULT_SENSOR_ZERO;
	}
	return NIBP_FAULT_NONE;
}

/* ============================================================================
 *  Bomba sin avance
 * ============================================================================ */
void nibp_pump_mon_init(nibp_pump_mon_t *m, const nibp_health_params_t *p, float ref_slope_mmhg_s)
{
	memset(m, 0, sizeof(*m));
	m->p = p;
	nibp_win_init(&m->w, step_of(p), p->max_gap_samples);
	m->ref_slope = ref_slope_mmhg_s;
	m->status = NIBP_MON_PENDING;
	m->slope = NAN;
	m->dp = NAN;
}

nibp_mon_status_t nibp_pump_mon_feed(nibp_pump_mon_t *m, uint32_t idx0, float p_mmhg, nibp_fault_info_t *info)
{
	const nibp_health_params_t *p = m->p;

	if (m->status != NIBP_MON_PENDING) {
		return m->status;   /* ya juzgada (o cortada antes): no se re-evalúa */
	}
	if (!m->have_t0) {
		m->have_t0 = true;
		m->t0_idx = idx0;
	}

	const float t = idx_to_s(idx0, m->t0_idx, p->idx_per_s);

	if (t >= p->pump_win_end_s) {
		const float expected = (p->pump_win_end_s - p->pump_win_start_s) * (float)p->sample_rate_hz;

		if (!nibp_win_ok(&m->w, expected, p->win_min_frac)) {
			m->status = NIBP_MON_DISCARDED;   /* huecos o pocas muestras: ni a favor ni en contra */
			return m->status;
		}
		m->slope = nibp_win_slope_per_s(&m->w, (float)p->sample_rate_hz);
		m->dp = nibp_win_change(&m->w);

		/* Dos criterios independientes a la vez: pendiente baja Y ΔP baja. */
		const float thr = p->pump_slope_frac * m->ref_slope;

		if (m->slope < thr && m->dp < p->pump_min_dp_mmhg) {
			info_set(info, NIBP_FAULT_PUMP_NO_ADVANCE, m->slope, m->dp, m->ref_slope);
			m->status = NIBP_MON_FAULT;
		} else {
			m->status = NIBP_MON_OK;
		}
		return m->status;
	}
	if (t >= p->pump_win_start_s) {
		nibp_win_push(&m->w, idx0, p_mmhg);
	}
	return NIBP_MON_PENDING;
}

void nibp_pump_mon_cut_early(nibp_pump_mon_t *m)
{
	if (m->status == NIBP_MON_PENDING) {
		m->status = NIBP_MON_OK;   /* sin ventana completa no hay nada que juzgar */
	}
}

/* ============================================================================
 *  Fuga en la retención
 * ============================================================================ */
void nibp_leak_mon_init(nibp_leak_mon_t *m, const nibp_health_params_t *p)
{
	memset(m, 0, sizeof(*m));
	m->p = p;
	nibp_win_init(&m->w, step_of(p), p->max_gap_samples);
	m->status = NIBP_MON_PENDING;
	m->leak_rate = NAN;
	m->dp = NAN;
}

nibp_mon_status_t nibp_leak_mon_feed(nibp_leak_mon_t *m, uint32_t idx0, float p_mmhg, nibp_fault_info_t *info)
{
	const nibp_health_params_t *p = m->p;

	if (m->status != NIBP_MON_PENDING) {
		return m->status;
	}
	if (!m->have_t0) {
		m->have_t0 = true;
		m->t0_idx = idx0;
	}

	const float t = idx_to_s(idx0, m->t0_idx, p->idx_per_s);
	const float t_end = p->leak_settle_s + p->leak_win_s;

	if (t >= t_end) {
		const float expected = p->leak_win_s * (float)p->sample_rate_hz;

		if (!nibp_win_ok(&m->w, expected, p->win_min_frac)) {
			m->status = NIBP_MON_DISCARDED;
			return m->status;
		}
		/* Positivo = la presión cae. */
		m->leak_rate = -nibp_win_slope_per_s(&m->w, (float)p->sample_rate_hz);
		m->dp = -nibp_win_change(&m->w);

		const float dp_min = p->leak_dp_frac * p->leak_fault_mmhg_s * p->leak_win_s;

		if (m->leak_rate > p->leak_fault_mmhg_s && m->dp >= dp_min) {
			info_set(info, NIBP_FAULT_LEAK, m->leak_rate, m->dp, p->leak_fault_mmhg_s);
			m->status = NIBP_MON_FAULT;
		} else {
			m->status = NIBP_MON_OK;
		}
		return m->status;
	}
	if (t >= p->leak_settle_s) {
		nibp_win_push(&m->w, idx0, p_mmhg);   /* se descarta el rebote del paro de la bomba */
	}
	return NIBP_MON_PENDING;
}

/* ============================================================================
 *  Válvula no libera
 * ============================================================================ */
void nibp_vent_mon_init(nibp_vent_mon_t *m, const nibp_health_params_t *p, float p_open_mmhg)
{
	memset(m, 0, sizeof(*m));
	m->p = p;
	m->p_open = p_open_mmhg;
	m->status = NIBP_MON_PENDING;
	m->vent_time_s = NAN;
	m->drop = NAN;
	m->expected = NAN;
}

#define VENT_OK_RUN        3U   /* muestras seguidas bajo vent_ok_mmhg para dar el vaciado por verificado */
#define VENT_MIN_BLK_N     10U  /* un bloque de 1 s con menos muestras que esto no se usa (0,2 s) */

nibp_mon_status_t nibp_vent_mon_feed(nibp_vent_mon_t *m, uint32_t idx0, float p_mmhg, nibp_fault_info_t *info)
{
	const nibp_health_params_t *p = m->p;

	if (m->status != NIBP_MON_PENDING) {
		return m->status;
	}
	if (!m->have_t0) {
		m->have_t0 = true;
		m->t0_idx = idx0;
	}

	const float t = idx_to_s(idx0, m->t0_idx, p->idx_per_s);

	/* Vaciado verificado: 3 muestras seguidas bajo el umbral (una sola podría ser ruido). */
	if (p_mmhg <= p->vent_ok_mmhg) {
		if (m->below_run < UINT8_MAX) {
			m->below_run++;
		}
		if (m->below_run >= VENT_OK_RUN) {
			m->vent_time_s = t;
			m->status = NIBP_MON_OK;
			return m->status;
		}
	} else {
		m->below_run = 0;
	}

	int nb = (int)floorf(p->vent_win_s);

	if (nb > NIBP_VENT_BLOCKS_MAX) {
		nb = NIBP_VENT_BLOCKS_MAX;
	}

	if (t < p->vent_win_s) {
		const int b = (int)t;

		if (b >= 0 && b < nb) {
			m->blk_sum[b] += p_mmhg;
			if (m->blk_n[b] < UINT16_MAX) {
				m->blk_n[b]++;
			}
		}
		m->n++;
		m->tail[m->tail_pos] = p_mmhg;
		m->tail_pos = (uint8_t)((m->tail_pos + 1U) % NIBP_WIN_AVG_N);
		if (m->tail_n < NIBP_WIN_AVG_N) {
			m->tail_n++;
		}
		return NIBP_MON_PENDING;
	}

	/* ---- Ventana cumplida sin llegar a vent_ok_mmhg: se juzga ---- */
	float tail_mean = m->p_open;

	if (m->tail_n > 0U) {
		float s = 0.0f;

		for (uint8_t i = 0; i < m->tail_n; i++) {
			s += m->tail[i];
		}
		tail_mean = s / (float)m->tail_n;
	}
	m->drop = m->p_open - tail_mean;
	m->expected = m->p_open - p->vent_ok_mmhg;
	if (m->expected < 0.0f) {
		m->expected = 0.0f;
	}

	/* ¿Bajó monótonamente? Medias de bloques de 1 s: ninguno sube más que la tolerancia sobre el anterior y
	 * el neto primero -> último baja al menos 2 tolerancias. Una presión plana, oscilante o creciente NO
	 * es monótona. */
	bool rose = false;
	int valid = 0;
	float first = 0.0f, prev = 0.0f;

	for (int b = 0; b < nb; b++) {
		if (m->blk_n[b] < VENT_MIN_BLK_N) {
			continue;
		}
		const float mean = m->blk_sum[b] / (float)m->blk_n[b];

		if (valid == 0) {
			first = mean;
		} else if (mean > prev + p->vent_mono_tol_mmhg) {
			rose = true;
		}
		prev = mean;
		valid++;
	}
	const bool monotone = (valid >= 2) && !rose && ((first - prev) >= 2.0f * p->vent_mono_tol_mmhg);

	if (m->drop < p->valve_min_dp_frac * m->expected && !monotone) {
		info_set(info, NIBP_FAULT_VALVE_NO_RELEASE, m->drop, m->expected, 0.0f);
		m->status = NIBP_MON_FAULT;
	} else {
		/* Vaciado lento pero que baja (o ya bajó lo esperado sin cruzar el umbral): solo aviso. */
		info_set(info, NIBP_FAULT_NONE, m->drop, m->expected, monotone ? 1.0f : 0.0f);
		m->status = NIBP_MON_WARN;
	}
	if (m->status == NIBP_MON_FAULT && info != NULL) {
		info->v[2] = 0.0f;   /* v[2]: 1 si bajó monótona (aquí no) */
	}
	return m->status;
}

/* ============================================================================
 *  Válvula no regula
 * ============================================================================ */
void nibp_reg_mon_init(nibp_reg_mon_t *m, const nibp_health_params_t *p)
{
	m->p = p;
	m->sat_ms = 0;
}

nibp_mon_status_t nibp_reg_mon_update(nibp_reg_mon_t *m, bool rate_valid, float rate_mmhg_s, bool duty_at_min,
				      bool duty_at_max, uint32_t dt_ms, nibp_fault_info_t *info)
{
	const nibp_health_params_t *p = m->p;

	if (!rate_valid || isnan(rate_mmhg_s)) {
		return NIBP_MON_OK;   /* sin tasa válida no se juzga (ni se cuenta ni se reinicia) */
	}

	/* Cuenta solo si el duty está saturado en el sentido en que NO puede corregir la tasa. */
	const bool bad = (duty_at_max && rate_mmhg_s > p->rate_max) || (duty_at_min && rate_mmhg_s < p->rate_min);

	if (!bad) {
		m->sat_ms = 0;
		return NIBP_MON_OK;
	}
	m->sat_ms += dt_ms;
	if (m->sat_ms >= p->valve_sat_ms) {
		info_set(info, NIBP_FAULT_VALVE_NO_REGULATE, rate_mmhg_s, (float)m->sat_ms / 1000.0f,
			 duty_at_max ? 1.0f : 0.0f);
		return NIBP_MON_FAULT;
	}
	return NIBP_MON_WARN;
}

/* ============================================================================
 *  Métricas y memoria entre ciclos
 * ============================================================================ */
void nibp_metrics_clear(nibp_cycle_metrics_t *m)
{
	for (int i = 0; i < NIBP_M_COUNT; i++) {
		m->v[i] = NAN;
	}
}

void nibp_hist_reset(nibp_hist_t *h)
{
	memset(h, 0, sizeof(*h));
}

static uint8_t hist_cap(const nibp_health_params_t *p)
{
	if (p->hist_n == 0U) {
		return 1U;
	}
	return (p->hist_n > NIBP_HIST_MAX) ? (uint8_t)NIBP_HIST_MAX : p->hist_n;
}

void nibp_hist_add(nibp_hist_t *h, const nibp_health_params_t *p, const nibp_cycle_metrics_t *m)
{
	const uint8_t cap = hist_cap(p);

	if (h->head >= cap) {
		h->head = 0;
	}
	h->m[h->head] = *m;
	h->head = (uint8_t)((h->head + 1U) % cap);
	if (h->n < cap) {
		h->n++;
	}
}

uint8_t nibp_hist_count(const nibp_hist_t *h, int field)
{
	uint8_t c = 0;

	if (field < 0 || field >= NIBP_M_COUNT) {
		return 0;
	}
	for (uint8_t i = 0; i < h->n; i++) {
		if (!isnan(h->m[i].v[field])) {
			c++;
		}
	}
	return c;
}

float nibp_hist_median(const nibp_hist_t *h, int field)
{
	float a[NIBP_HIST_MAX];
	uint8_t n = 0;

	if (field < 0 || field >= NIBP_M_COUNT) {
		return NAN;
	}
	for (uint8_t i = 0; i < h->n; i++) {
		const float v = h->m[i].v[field];

		if (isnan(v)) {
			continue;
		}
		/* Inserción ordenada. */
		uint8_t j = n++;

		while (j > 0U && a[j - 1U] > v) {
			a[j] = a[j - 1U];
			j--;
		}
		a[j] = v;
	}
	if (n == 0U) {
		return NAN;
	}
	if ((n & 1U) != 0U) {
		return a[n / 2U];
	}
	return 0.5f * (a[n / 2U - 1U] + a[n / 2U]);
}

float nibp_hist_ref(const nibp_hist_t *h, const nibp_health_params_t *p, int field)
{
	if (field < 0 || field >= NIBP_M_COUNT) {
		return NAN;
	}
	if (nibp_hist_count(h, field) >= p->hist_min) {
		return nibp_hist_median(h, field);
	}
	return p->nominal.v[field];
}
