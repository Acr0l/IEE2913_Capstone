#include "nibp_algo.h"

#include <math.h>
#include <stddef.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ============================================================================
 *  Envolvente: detección de extremos
 * ============================================================================ */
void nibp_algo_init(nibp_algo_t *a, float min_amp_counts, uint16_t min_sep_samples)
{
	a->count = 0;
	a->overflow = false;
	a->min_amp = min_amp_counts;
	a->min_sep = min_sep_samples;
	a->n = 0;
	a->last_ac = 0.0f;
	a->last_cuff = 0.0f;
	a->last_slope_sign = 0;
	a->have_prev = false;
	a->prev_type = 0;
	a->prev_val = 0.0f;
	a->prev_n = 0;
}

static uint16_t clamp_u16(float v)
{
	if (v <= 0.0f) {
		return 0;
	}
	if (v >= 65535.0f) {
		return 65535;
	}
	return (uint16_t)(v + 0.5f);
}

/* Procesa un extremo local ya detectado (tipo +1 máximo / -1 mínimo, valor, índice de muestra y
 * presión de manga en ese instante). Devuelve true si cerró una entrada de la envolvente. */
static bool on_extremum(nibp_algo_t *a, int8_t type, float val, uint32_t n, float cuff)
{
	if (!a->have_prev) {
		a->have_prev = true;
		a->prev_type = type;
		a->prev_val = val;
		a->prev_n = n;
		return false;
	}

	if (type == a->prev_type) {
		/* Dos extremos del mismo signo seguidos: el intermedio de signo opuesto se descartó por
		 * ruido o por quedar demasiado cerca. Se conserva el más extremo de los dos. */
		const bool more_extreme = (type > 0) ? (val > a->prev_val) : (val < a->prev_val);

		if (more_extreme) {
			a->prev_val = val;
			a->prev_n = n;
		}
		return false;
	}

	/* Extremo de signo opuesto al previo. */
	if ((n - a->prev_n) < a->min_sep) {
		return false;   /* demasiado cerca (< 0,2 s): rebote de ruido, se ignora */
	}

	const float amp = fabsf(val - a->prev_val);

	if (amp < a->min_amp) {
		return false;   /* amplitud de ruido: se descarta y se conserva el extremo previo */
	}

	bool stored = false;

	if (a->count < NIBP_ALGO_MAX_ENTRIES) {
		a->e[a->count].amp_q = clamp_u16(amp * NIBP_ALGO_AMP_SCALE);
		a->e[a->count].p_x10 = clamp_u16(cuff * 10.0f);
		a->count++;
		stored = true;
	} else {
		a->overflow = true;   /* se detiene el registro; el ciclo se evalúa con lo acumulado */
	}

	a->prev_type = type;
	a->prev_val = val;
	a->prev_n = n;
	return stored;
}

bool nibp_algo_feed(nibp_algo_t *a, float ac_filtered, float cuff_mmhg)
{
	bool stored = false;
	const float slope = ac_filtered - a->last_ac;
	const int8_t sign = (slope > 0.0f) ? 1 : ((slope < 0.0f) ? -1 : 0);

	/* Un cambio de signo de la pendiente significa que la muestra ANTERIOR fue un extremo. */
	if (a->n > 0U && sign != 0 && a->last_slope_sign != 0 && sign != a->last_slope_sign) {
		const int8_t type = (a->last_slope_sign > 0) ? 1 : -1;   /* venía subiendo -> máximo */

		stored = on_extremum(a, type, a->last_ac, a->n - 1U, a->last_cuff);
	}

	if (sign != 0) {
		a->last_slope_sign = sign;
	}
	a->last_ac = ac_filtered;
	a->last_cuff = cuff_mmhg;
	a->n++;
	return stored;
}

/* ============================================================================
 *  Estimación
 * ============================================================================ */

/* Amplitud de la entrada i con suavizado de media centrada de `n` puntos (recortada en los
 * bordes). n <= 1: sin suavizar (idéntico al informe). */
static float env_amp(const nibp_algo_t *a, uint16_t i, uint8_t n)
{
	const int half = (n > 1U) ? (int)(n / 2U) : 0;
	int lo = (int)i - half;
	int hi = (int)i + half;

	if (lo < 0) {
		lo = 0;
	}
	if (hi > (int)a->count - 1) {
		hi = (int)a->count - 1;
	}

	float sum = 0.0f;

	for (int k = lo; k <= hi; k++) {
		sum += (float)a->e[k].amp_q;
	}
	return (sum / (float)(hi - lo + 1)) / NIBP_ALGO_AMP_SCALE;
}

static float env_p(const nibp_algo_t *a, uint16_t i)
{
	return (float)a->e[i].p_x10 / 10.0f;
}

nibp_est_status_t nibp_algo_estimate(const nibp_algo_t *a, const nibp_est_params_t *p,
				     nibp_est_result_t *out)
{
	nibp_est_result_t r = {0};

	r.n_entries = a->count;
	if (out != NULL) {
		*out = r;
	}

	if (a->count < (uint16_t)(2U * p->min_beats)) {
		return NIBP_EST_FEW_BEATS;
	}

	/* Amplitud máxima (de la envolvente suavizada). */
	uint16_t max_idx = 0;
	float max_amp = 0.0f;

	for (uint16_t i = 0; i < a->count; i++) {
		const float v = env_amp(a, i, p->smooth_n);

		if (v > max_amp) {
			max_amp = v;
			max_idx = i;
		}
	}
	if (max_amp <= 0.0f) {
		return NIBP_EST_NO_PEAK;
	}

	r.max_idx = max_idx;
	r.max_amp = max_amp;
	r.first_beat_high = (env_amp(a, 0, p->smooth_n) / max_amp) >= p->sbp_ratio;
	if (out != NULL) {
		*out = r;
	}

	if (max_idx < p->min_side_points) {
		return NIBP_EST_FEW_BEFORE;
	}
	if ((uint16_t)(a->count - 1U - max_idx) < p->min_side_points) {
		return NIBP_EST_FEW_AFTER;
	}

	/* PAS: primer punto antes del máximo con A/Amáx >= sbp_ratio. Debe haber al menos un punto
	 * previo POR DEBAJO (si el primero ya está sobre el 70 %, el cruce no está acotado). */
	int sbp_i = -1;

	for (uint16_t i = 0; i < max_idx; i++) {
		if ((env_amp(a, i, p->smooth_n) / max_amp) >= p->sbp_ratio) {
			sbp_i = (int)i;
			break;
		}
	}
	if (sbp_i <= 0) {   /* -1: nunca cruzó; 0: ya estaba arriba desde el primer punto */
		return NIBP_EST_NO_SBP_CROSS;
	}

	/* PAD: primer punto posterior al máximo con A/Amáx <= dbp_ratio. */
	int dbp_i = -1;

	for (uint16_t i = (uint16_t)(max_idx + 1U); i < a->count; i++) {
		if ((env_amp(a, i, p->smooth_n) / max_amp) <= p->dbp_ratio) {
			dbp_i = (int)i;
			break;
		}
	}
	if (dbp_i < 0) {
		return NIBP_EST_NO_DBP_CROSS;
	}

	const float map = env_p(a, max_idx);
	const float sbp = env_p(a, (uint16_t)sbp_i);
	const float dbp = env_p(a, (uint16_t)dbp_i);

	if (!(dbp < map && map < sbp)) {
		return NIBP_EST_BAD_ORDER;
	}
	if ((sbp - dbp) < p->pp_min_mmhg || (sbp - dbp) > p->pp_max_mmhg) {
		return NIBP_EST_BAD_PULSE_PRESSURE;
	}

	r.map_mmhg = map;
	r.sbp_mmhg = sbp;
	r.dbp_mmhg = dbp;
	if (out != NULL) {
		*out = r;
	}
	return NIBP_EST_OK;
}

const char *nibp_est_status_str(nibp_est_status_t s)
{
	switch (s) {
	case NIBP_EST_OK:                 return "ok";
	case NIBP_EST_FEW_BEATS:          return "pocos latidos";
	case NIBP_EST_NO_PEAK:            return "sin amplitud maxima";
	case NIBP_EST_FEW_BEFORE:         return "pocos puntos antes del maximo";
	case NIBP_EST_FEW_AFTER:          return "pocos puntos despues del maximo";
	case NIBP_EST_NO_SBP_CROSS:       return "sin cruce de PAS";
	case NIBP_EST_NO_DBP_CROSS:       return "sin cruce de PAD";
	case NIBP_EST_BAD_ORDER:          return "orden PAD<PAM<PAS invalido";
	case NIBP_EST_BAD_PULSE_PRESSURE: return "presion de pulso fuera de rango";
	}
	return "?";
}

bool nibp_algo_early_end(const nibp_algo_t *a, const nibp_est_params_t *p, float frac,
			 uint16_t beats)
{
	const uint16_t need = (uint16_t)(2U * beats);

	if (a->count < need || a->count == 0U) {
		return false;
	}

	/* Amplitud máxima de la envolvente suavizada. */
	float max_amp = 0.0f;

	for (uint16_t i = 0; i < a->count; i++) {
		const float v = env_amp(a, i, p->smooth_n);

		if (v > max_amp) {
			max_amp = v;
		}
	}
	if (max_amp <= 0.0f) {
		return false;
	}

	for (uint16_t k = 0; k < need; k++) {
		const uint16_t i = (uint16_t)(a->count - 1U - k);

		if (env_amp(a, i, p->smooth_n) >= frac * max_amp) {
			return false;
		}
	}

	/* Las últimas `need` entradas están bajo frac*Amáx. Solo se corta si ya hay una lectura válida. */
	return nibp_algo_estimate(a, p, NULL) == NIBP_EST_OK;
}

/* ============================================================================
 *  Utilitarios de señal
 * ============================================================================ */
void nibp_lp_init(nibp_lp_t *f, float cutoff_hz, float sample_rate_hz)
{
	const float dt = 1.0f / sample_rate_hz;
	const float rc = 1.0f / (2.0f * (float)M_PI * cutoff_hz);

	f->alpha = dt / (rc + dt);
	f->y = 0.0f;
	f->init = false;
}

float nibp_lp_apply(nibp_lp_t *f, float x)
{
	if (!f->init) {
		f->y = x;
		f->init = true;
		return x;
	}
	f->y += f->alpha * (x - f->y);
	return f->y;
}

void nibp_slope_init(nibp_slope_t *s, uint16_t window_samples)
{
	s->cap = (window_samples > NIBP_ALGO_SLOPE_MAX) ? NIBP_ALGO_SLOPE_MAX : window_samples;
	if (s->cap < 2U) {
		s->cap = 2U;
	}
	nibp_slope_reset(s);
}

void nibp_slope_reset(nibp_slope_t *s)
{
	s->n = 0;
	s->head = 0;
}

void nibp_slope_push(nibp_slope_t *s, float y)
{
	s->y[s->head] = y;
	s->head = (uint16_t)((s->head + 1U) % s->cap);
	if (s->n < s->cap) {
		s->n++;
	}
}

bool nibp_slope_full(const nibp_slope_t *s)
{
	return s->n >= s->cap;
}

float nibp_slope_per_sample(const nibp_slope_t *s)
{
	if (s->n < 2U) {
		return 0.0f;
	}

	/* La muestra k (0 = la más antigua) está en (head - n + k) mod cap. */
	const float n = (float)s->n;
	const float xm = (n - 1.0f) * 0.5f;
	float ym = 0.0f;

	for (uint16_t k = 0; k < s->n; k++) {
		ym += s->y[(s->head + s->cap - s->n + k) % s->cap];
	}
	ym /= n;

	float sxy = 0.0f;
	float sxx = 0.0f;

	for (uint16_t k = 0; k < s->n; k++) {
		const float dx = (float)k - xm;
		const float dy = s->y[(s->head + s->cap - s->n + k) % s->cap] - ym;

		sxy += dx * dy;
		sxx += dx * dx;
	}
	return (sxx > 0.0f) ? (sxy / sxx) : 0.0f;
}

bool nibp_slope_fit(const nibp_slope_t *s, float *slope_per_sample, float *end_value)
{
	if (s->n < 2U) {
		return false;
	}

	const float n = (float)s->n;
	const float xm = (n - 1.0f) * 0.5f;
	float ym = 0.0f;

	for (uint16_t k = 0; k < s->n; k++) {
		ym += s->y[(s->head + s->cap - s->n + k) % s->cap];
	}
	ym /= n;

	float sxy = 0.0f;
	float sxx = 0.0f;

	for (uint16_t k = 0; k < s->n; k++) {
		const float dx = (float)k - xm;

		sxy += dx * (s->y[(s->head + s->cap - s->n + k) % s->cap] - ym);
		sxx += dx * dx;
	}

	const float b = (sxx > 0.0f) ? (sxy / sxx) : 0.0f;

	*slope_per_sample = b;
	*end_value = ym + b * ((n - 1.0f) - xm);
	return true;
}

/* ============================================================================
 *  Controlador del desinflado
 * ============================================================================ */
static float clampf(float v, float lo, float hi)
{
	return (v < lo) ? lo : ((v > hi) ? hi : v);
}

void nibp_defl_init(nibp_defl_ctrl_t *c, const nibp_defl_params_t *p, float duty_initial)
{
	c->p = *p;
	c->duty = clampf(duty_initial, p->duty_min, p->duty_max);
	c->p_ref = 0.0f;
	c->t = 0.0f;
	c->started = false;
	c->r_ref = 0.0f;
	c->e_rate = 0.0f;
	c->e_int = 0.0f;
}

float nibp_defl_update(nibp_defl_ctrl_t *c, bool ready, float p_hat, float rate, float duty0, float dt_s)
{
	const nibp_defl_params_t *p = &c->p;

	if (!ready) {
		return c->duty;   /* sin medición: se mantiene (sale sellada de la retención) */
	}
	if (!c->started) {
		c->started = true;
		c->p_ref = p_hat;
		c->t = 0.0f;
	} else {
		c->t += dt_s;
	}

	/* Arranque suave: la tasa de referencia sube linealmente hasta la meta. */
	c->r_ref = (p->softstart_s > 0.0f && c->t < p->softstart_s) ? p->rate_target * (c->t / p->softstart_s)
								       : p->rate_target;
	const float prev_ref = c->p_ref;

	c->p_ref -= c->r_ref * dt_s;

	/* Anti-windup 1: tope del término integral. */
	const float e_lim = (p->ki > 0.0f) ? (p->i_limit / p->ki) : 0.0f;
	float e_int = clampf(c->p_ref - p_hat, -e_lim, e_lim);

	const float e_rate = rate - c->r_ref;
	const float cmd = duty0 + p->kp * e_rate + p->ki * e_int;
	const float step = p->slew_pct_s * dt_s;
	const float sat = clampf(cmd, p->duty_min, p->duty_max);
	const float d = clampf(sat, c->duty - step, c->duty + step);

	/* Anti-windup 2: con el comando SATURADO (fuera de [duty_min, duty_max]) en el sentido en que el término I
	 * empuja, la referencia no sigue alejándose: se retiene el error integral anterior. El límite de
	 * pendiente no congela el integral: es transitorio y congelarlo dejaría un sesgo de tasa permanente. */
	const float prev_e = clampf(prev_ref - p_hat, -e_lim, e_lim);

	if ((sat < cmd && e_int > prev_e) || (sat > cmd && e_int < prev_e)) {
		e_int = prev_e;
	}
	c->p_ref = p_hat + e_int;
	c->e_rate = e_rate;
	c->e_int = e_int;
	c->duty = d;
	return d;
}
