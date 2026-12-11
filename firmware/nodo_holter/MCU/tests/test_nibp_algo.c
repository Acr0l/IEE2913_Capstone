/* Pruebas en el PC de nibp_algo (plan, paso 7). Compilar y correr con:  make -C tests
 *
 * Genera desinflados sintéticos (rampa lineal de presión, AC = envolvente gaussiana asimétrica x
 * seno de la FC + ruido), los pasa por la MISMA cadena que el firmware (IIR 0,5-5 Hz de filters.c,
 * suavizado de presión de nibp_algo) y comprueba PAM/PAS/PAD y los casos inválidos.
 * No usa Zephyr: solo libc y math. */
#include "../nibp_algo.h"
#include "../filters.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS            50.0f
#define MIN_AMP       8.0f     /* 2 * ADC_SCALE_VS_12BIT con 14 bit */
#define MIN_SEP       10       /* 0,2 s */

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FALLA: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static float frand(void) { return (float)rand() / (float)RAND_MAX; }
static float gauss(void)
{
	float u = frand() + 1e-9f, v = frand();
	return sqrtf(-2.0f * logf(u)) * cosf(6.2831853f * v);
}

typedef struct {
	float p_start, p_end, rate;      /* mmHg, mmHg, mmHg/s */
	float map, w_hi, w_lo, a0;       /* envolvente: centro, anchos (lado alto/bajo) y amplitud p-p */
	float hr_hz, noise;              /* FC y ruido (cuentas, sigma) */
	float seconds_dead;              /* si > 0: sin latidos (solo ruido) */
} scen_t;

static const nibp_est_params_t PARAMS = {
	.sbp_ratio = 0.70f, .dbp_ratio = 0.65f, .smooth_n = 1, .min_beats = 8,
	.min_side_points = 3, .pp_min_mmhg = 15.0f, .pp_max_mmhg = 120.0f,
};

/* Corre el escenario y devuelve el estado; `stop_early` aplica el criterio de término temprano. */
static nibp_est_status_t run(const scen_t *s, nibp_algo_t *algo, nibp_est_result_t *res,
			     bool stop_early, float *p_end_reached, bool dead)
{
	iir_bandpass_t bp;
	nibp_lp_t lp;
	float p = s->p_start, phase = 0.0f;

	iir_bandpass_init(&bp, 0.5f, 5.0f, FS);
	nibp_lp_init(&lp, 0.3f, FS);
	nibp_algo_init(algo, MIN_AMP, MIN_SEP);

	while (p > s->p_end) {
		const float a = (p >= s->map ? 1.0f : 1.0f) *
			s->a0 * expf(-0.5f * powf((p - s->map) / (p >= s->map ? s->w_hi : s->w_lo), 2.0f));
		phase += 6.2831853f * s->hr_hz / FS;
		const float ac = 8192.0f + (dead ? 0.0f : 0.5f * a * sinf(phase)) + s->noise * gauss();
		const float p_s = nibp_lp_apply(&lp, p + 0.3f * gauss());
		const float acf = iir_bandpass_apply(&bp, ac);

		if (nibp_algo_feed(algo, acf, p_s) && stop_early &&
		    nibp_algo_early_end(algo, &PARAMS, 0.40f, 5)) {
			break;
		}
		p -= s->rate / FS;
	}
	if (p_end_reached) {
		*p_end_reached = p;
	}
	return nibp_algo_estimate(algo, &PARAMS, res);
}

static float expect_sbp(const scen_t *s) { return s->map + s->w_hi * sqrtf(2.0f * logf(1.0f / 0.70f)); }
static float expect_dbp(const scen_t *s) { return s->map - s->w_lo * sqrtf(2.0f * logf(1.0f / 0.65f)); }

static nibp_algo_t algo;   /* estático: 1,6 KB, no va a la pila */

static void test_normal(void)
{
	printf("[normal] MAP 90, ancho 28/22, 70 lpm, ruido 1,5\n");
	scen_t s = { 200, 40, 2.5f, 90, 28, 22, 60, 70.0f / 60.0f, 1.5f, 0 };
	nibp_est_result_t r;
	nibp_est_status_t st = run(&s, &algo, &r, false, NULL, false);

	printf("  estado=%s  PAM/PAS/PAD=%.1f/%.1f/%.1f  esperado=%.1f/%.1f/%.1f  entradas=%u\n",
	       nibp_est_status_str(st), r.map_mmhg, r.sbp_mmhg, r.dbp_mmhg, s.map,
	       expect_sbp(&s), expect_dbp(&s), r.n_entries);
	CHECK(st == NIBP_EST_OK, "esperaba OK");
	CHECK(fabsf(r.map_mmhg - s.map) <= 6.0f, "PAM fuera de +-6");
	CHECK(fabsf(r.sbp_mmhg - expect_sbp(&s)) <= 6.0f, "PAS fuera de +-6");
	CHECK(fabsf(r.dbp_mmhg - expect_dbp(&s)) <= 6.0f, "PAD fuera de +-6");
	CHECK(!algo.overflow, "no debe desbordar el almacen");
}

/* Monte Carlo: n corridas con fase y ruido distintos. Devuelve validas y rms de PAS/PAD respecto de lo esperado. */
static void montecarlo(float hr_bpm, float noise, uint8_t smooth_n, int n, int *valid,
		       float *rms_sbp, float *rms_dbp)
{
	nibp_est_params_t pr = PARAMS;
	double ss = 0.0, sd = 0.0;

	pr.smooth_n = smooth_n;
	*valid = 0;
	for (int it = 0; it < n; it++) {
		scen_t s = { 200, 40, 2.5f, 95, 30, 24, 60, hr_bpm / 60.0f, noise, 0 };
		nibp_est_result_t r;

		(void)run(&s, &algo, &r, false, NULL, false);
		if (nibp_algo_estimate(&algo, &pr, &r) != NIBP_EST_OK) {
			continue;
		}
		const float es = r.sbp_mmhg - expect_sbp(&s);
		const float ed = r.dbp_mmhg - expect_dbp(&s);

		ss += (double)es * es;
		sd += (double)ed * ed;
		(*valid)++;
	}
	*rms_sbp = (*valid > 0) ? (float)sqrt(ss / *valid) : 999.0f;
	*rms_dbp = (*valid > 0) ? (float)sqrt(sd / *valid) : 999.0f;
}

static void test_hr_range(void)
{
	printf("[FC] 45, 70 y 130 lpm, ruido 1,5, 100 corridas c/u (N=1, como el informe)\n");
	const float hrs[] = { 45.0f, 70.0f, 130.0f };

	for (unsigned i = 0; i < 3; i++) {
		int valid;
		float rs, rd;

		montecarlo(hrs[i], 1.5f, 1, 100, &valid, &rs, &rd);
		printf("  %3.0f lpm: validas %3d/100  rms PAS %.1f  rms PAD %.1f mmHg\n", hrs[i], valid, rs, rd);
		CHECK(valid >= 99, "demasiadas lecturas invalidas a %.0f lpm", hrs[i]);
		CHECK(rs <= 8.0f, "rms PAS > 8 mmHg a %.0f lpm", hrs[i]);
		CHECK(rd <= 8.0f, "rms PAD > 8 mmHg a %.0f lpm", hrs[i]);
	}
}

static void test_noise_smoothing(void)
{
	printf("[ruido alto] sigma 4 cuentas, 70 lpm: el suavizado N=3 baja el error de PAD\n");
	int v1, v3;
	float s1, d1, s3, d3;

	montecarlo(70.0f, 4.0f, 1, 100, &v1, &s1, &d1);
	montecarlo(70.0f, 4.0f, 3, 100, &v3, &s3, &d3);
	printf("  N=1: validas %d  rms PAS %.1f PAD %.1f | N=3: validas %d  rms PAS %.1f PAD %.1f\n",
	       v1, s1, d1, v3, s3, d3);
	CHECK(d3 < d1, "N=3 deberia mejorar la PAD con ruido alto");
	CHECK(d3 <= 9.0f, "rms PAD con N=3 > 9 mmHg");
}

static void test_hypertensive(void)
{
	printf("[hipertenso] MAP 125, inflado a 250\n");
	scen_t s = { 250, 40, 2.5f, 125, 32, 26, 55, 80.0f / 60.0f, 1.5f, 0 };
	nibp_est_result_t r;
	nibp_est_status_t st = run(&s, &algo, &r, false, NULL, false);

	printf("  %s  %.1f/%.1f/%.1f (esp. %.1f/%.1f/%.1f)\n", nibp_est_status_str(st), r.map_mmhg,
	       r.sbp_mmhg, r.dbp_mmhg, s.map, expect_sbp(&s), expect_dbp(&s));
	CHECK(st == NIBP_EST_OK, "esperaba OK");
	CHECK(fabsf(r.sbp_mmhg - expect_sbp(&s)) <= 7.0f, "PAS fuera de +-7");
	CHECK(fabsf(r.dbp_mmhg - expect_dbp(&s)) <= 7.0f, "PAD fuera de +-7");
}

static void test_no_beats(void)
{
	printf("[sin latidos] solo ruido: debe ser INVALIDA, sin valores por defecto\n");
	scen_t s = { 200, 40, 2.5f, 90, 28, 22, 60, 1.2f, 1.0f, 0 };
	nibp_est_result_t r;
	nibp_est_status_t st = run(&s, &algo, &r, false, NULL, true);

	printf("  estado=%s entradas=%u\n", nibp_est_status_str(st), r.n_entries);
	CHECK(st != NIBP_EST_OK, "una lectura sin latidos no puede ser valida");
}

static void test_first_beat_high(void)
{
	printf("[inflado bajo] el primer punto ya supera el 70 %%: invalida + first_beat_high\n");
	/* Empieza a 110 mmHg, con MAP 90 y PAS esperada 113: la rama alta no queda acotada. */
	scen_t s = { 105, 40, 2.5f, 90, 28, 22, 60, 70.0f / 60.0f, 1.5f, 0 };
	nibp_est_result_t r;
	nibp_est_status_t st = run(&s, &algo, &r, false, NULL, false);

	printf("  estado=%s first_beat_high=%d\n", nibp_est_status_str(st), r.first_beat_high);
	CHECK(st == NIBP_EST_NO_SBP_CROSS, "esperaba NO_SBP_CROSS");
	CHECK(r.first_beat_high, "debe avisar que el inflado quedo bajo");
}

static void test_stopped_too_early(void)
{
	printf("[corte prematuro] desinflado detenido antes de la PAD: sin cruce de PAD\n");
	scen_t s = { 200, 80, 2.5f, 90, 28, 22, 60, 70.0f / 60.0f, 1.5f, 0 };
	nibp_est_result_t r;
	nibp_est_status_t st = run(&s, &algo, &r, false, NULL, false);

	printf("  estado=%s\n", nibp_est_status_str(st));
	CHECK(st == NIBP_EST_NO_DBP_CROSS || st == NIBP_EST_FEW_AFTER, "esperaba falta de rama baja");
}

static void test_early_end(void)
{
	printf("[termino temprano] corta antes de 40 mmHg y la lectura sigue siendo valida\n");
	scen_t s = { 200, 20, 2.5f, 90, 28, 22, 60, 70.0f / 60.0f, 1.5f, 0 };
	nibp_est_result_t r;
	float p_end;
	nibp_est_status_t st = run(&s, &algo, &r, true, &p_end, false);

	printf("  estado=%s, el desinflado corto en %.1f mmHg  %.1f/%.1f/%.1f\n",
	       nibp_est_status_str(st), p_end, r.map_mmhg, r.sbp_mmhg, r.dbp_mmhg);
	CHECK(st == NIBP_EST_OK, "esperaba OK");
	CHECK(p_end > 40.0f, "debia cortar antes de llegar a 40 mmHg (corto en %.1f)", p_end);
	CHECK(p_end < 90.0f, "no debe cortar antes de pasar el maximo (%.1f)", p_end);
	CHECK(fabsf(r.dbp_mmhg - expect_dbp(&s)) <= 6.0f, "PAD fuera de +-6");
	CHECK(p_end < 150.0f, "corte demasiado temprano (amplitudes aun pequenas)");
}

static void test_overflow(void)
{
	printf("[desborde] 400 entradas maximo: no escribe fuera y evalua con lo acumulado\n");
	nibp_algo_init(&algo, 1.0f, 1);
	for (int i = 0; i < 20000; i++) {
		/* seno de amplitud creciente: genera entradas sin parar */
		nibp_algo_feed(&algo, 100.0f * sinf(0.9f * (float)i), 100.0f - 0.001f * (float)i);
	}
	printf("  entradas=%u overflow=%d\n", algo.count, algo.overflow);
	CHECK(algo.count == NIBP_ALGO_MAX_ENTRIES, "el almacen debe quedar lleno");
	CHECK(algo.overflow, "debe marcar overflow");
	nibp_est_result_t r;
	(void)nibp_algo_estimate(&algo, &PARAMS, &r);   /* no debe romper */
	CHECK(sizeof(nibp_env_entry_t) == 4, "la entrada debe ocupar 4 B");
}

static void test_smooth3(void)
{
	printf("[suavizado N=3] la envolvente suavizada tambien da una lectura coherente\n");
	nibp_est_params_t p3 = PARAMS;
	p3.smooth_n = 3;
	scen_t s = { 200, 40, 2.5f, 90, 28, 22, 60, 70.0f / 60.0f, 1.5f, 0 };
	nibp_est_result_t r;
	(void)run(&s, &algo, &r, false, NULL, false);
	nibp_est_status_t st = nibp_algo_estimate(&algo, &p3, &r);

	printf("  estado=%s %.1f/%.1f/%.1f\n", nibp_est_status_str(st), r.map_mmhg, r.sbp_mmhg, r.dbp_mmhg);
	CHECK(st == NIBP_EST_OK, "esperaba OK");
	CHECK(fabsf(r.map_mmhg - 90.0f) <= 6.0f, "PAM fuera de +-6");
}

static void test_slope_and_lp(void)
{
	printf("[regresion] pendiente de una rampa con ruido y respuesta del suavizado\n");
	nibp_slope_t sl;
	nibp_lp_t lp;

	nibp_slope_init(&sl, 150);
	nibp_lp_init(&lp, 0.3f, FS);
	CHECK(!nibp_slope_full(&sl), "no debe estar llena al inicio");
	for (int i = 0; i < 400; i++) {            /* mas que la ventana: prueba el anillo */
		float y = 200.0f - 2.5f * ((float)i / FS) + 0.4f * gauss();

		nibp_slope_push(&sl, nibp_lp_apply(&lp, y) + (i % 25 == 0 ? 0.0f : 0.0f));
	}
	float rate = -nibp_slope_per_sample(&sl) * FS;

	printf("  tasa estimada = %.3f mmHg/s (real 2.500)\n", rate);
	CHECK(nibp_slope_full(&sl), "debe estar llena");
	CHECK(fabsf(rate - 2.5f) <= 0.15f, "tasa fuera de +-0,15 mmHg/s");
}

/* Controlador del desinflado con un modelo de manga + válvula: caudal de salida proporcional a la fracción
 * ABIERTA (100 - duty) y a sqrt(P), con una constante de tiempo de 150 ms de la válvula, fuga pequeña,
 * oscilaciones del pulso y ruido del sensor (sigma 0,17 mmHg, el medido). g escala la sensibilidad real de la
 * válvula respecto de la tabla duty0 (1 = la tabla es exacta). */
typedef float duty0_table_t[4][2];
static const duty0_table_t TAB_100HZ = { {40.0f, 88.0f}, {100.0f, 90.0f}, {160.0f, 92.0f}, {250.0f, 93.0f} };
/* La del firmware actual (válvula a 10 Hz, NIBP_DEFLATE_DUTY0_TABLE de app_config.h). */
static const duty0_table_t TAB_10HZ = { {40.0f, 20.0f}, {100.0f, 45.0f}, {160.0f, 57.0f}, {250.0f, 65.0f} };
static const duty0_table_t *g_tab = &TAB_100HZ;

static float duty0_tab(float p)
{
	const duty0_table_t *t = g_tab;

	if (p <= (*t)[0][0]) {
		return (*t)[0][1];
	}
	for (int i = 1; i < 4; i++) {
		if (p <= (*t)[i][0]) {
			return (*t)[i - 1][1] + (p - (*t)[i - 1][0]) / ((*t)[i][0] - (*t)[i - 1][0]) * ((*t)[i][1] - (*t)[i - 1][1]);
		}
	}
	return (*t)[3][1];
}

/* Planta y parámetros de la simulación: los originales (válvula a 100 Hz) o los actuales (10 Hz). */
static float g_plant_k = 0.25f;   /* mmHg/s por % abierto a 100 mmHg */
static nibp_defl_params_t g_dp = { .kp = 2.0f, .ki = 4.0f, .rate_target = 3.0f, .softstart_s = 3.0f,
				   .duty_min = 5.0f, .duty_max = 98.0f, .slew_pct_s = 7.5f, .i_limit = 30.0f };

static void defl_sim(float g, float p0, float *mean, float *sd, float *max_first, float *dur)
{
	const nibp_defl_params_t dp = g_dp;
	nibp_defl_ctrl_t c;
	nibp_slope_t sl;
	float p = p0, d_eff = 98.0f, t = 0.0f, rate = 0.0f;
	double sum = 0, sum2 = 0;
	int n = 0, k = 0;
	float p8 = -1.0f;

	nibp_defl_init(&c, &dp, 98.0f);
	nibp_slope_init(&sl, 100);   /* 2 s */
	*max_first = 0.0f;
	while (p > 40.0f && t < 150.0f) {
		d_eff += (c.duty - d_eff) * (1.0f / FS) / 0.15f;
		p += (-(g_plant_k * g) * (100.0f - d_eff) * sqrtf(p / 100.0f) - 0.2f * p / 250.0f) / FS;
		t += 1.0f / FS;
		const float osc = 1.5f * sinf(6.2831853f * 1.2f * t) * expf(-((p - 95.0f) / 30.0f) * ((p - 95.0f) / 30.0f));

		nibp_slope_push(&sl, p + osc + 0.17f * gauss());
		if (++k >= 10) {   /* 200 ms */
			k = 0;
			float b, pe;
			const bool ready = (sl.n >= 50) && nibp_slope_fit(&sl, &b, &pe);

			if (ready) {
				rate = -b * FS;
			}
			nibp_defl_update(&c, ready, pe, rate, duty0_tab(pe), 0.2f);
			if (ready && t < 6.0f && rate > *max_first) {
				*max_first = rate;
			}
			if (ready && t > 8.0f) {
				if (p8 < 0.0f) {
					p8 = p;
					sum = t;   /* reutilizado: instante de p8 */
				}
				sum2 += (double)(rate - 3.0f) * (rate - 3.0f);
				n++;
			}
		}
	}
	/* Tasa media REAL de la manga desde t = 8 s (lo que cuenta para PRS-4) y dispersión de la tasa estimada
	 * respecto de la meta. */
	*mean = (p8 - p) / (t - (float)sum);
	*sd = (float)sqrt(sum2 / n);
	*dur = t;
}

static void test_deflate_controller(void)
{
	printf("\n[desinflado] PI Kp=2 Ki=4, meta 3,0 mmHg/s, arranque suave de 3 s, desde 180 mmHg\n");
	const float gs[] = { 0.5f, 1.0f, 2.0f };

	for (unsigned i = 0; i < 3; i++) {
		float m, sd, mx, dur;

		defl_sim(gs[i], 180.0f, &m, &sd, &mx, &dur);
		printf("  valvula x%.1f: tasa media real %.2f, rms de la tasa estimada %.2f, max en los primeros 6 s %.2f, %.0f s de 180 a 40 mmHg\n",
		       (double)gs[i], (double)m, (double)sd, (double)mx, (double)dur);
		CHECK(fabsf(m - 3.0f) <= 0.15f, "la tasa media debe quedar en 3,0 +- 0,15 mmHg/s");
		CHECK(mx <= 4.0f, "sin sobrepaso fuerte de la tasa en la transición");
		if (gs[i] <= 1.0f) {
			CHECK(sd <= 0.3f, "con la tabla duty0 correcta o conservadora la tasa no oscila");
		}
	}
	float m, sd, mx, dur;

	defl_sim(1.0f, 220.0f, &m, &sd, &mx, &dur);
	printf("  desde 220 mmHg: tasa media %.2f, sd %.2f\n", (double)m, (double)sd);
	CHECK(fabsf(m - 3.0f) <= 0.15f, "desde 220 mmHg la tasa media debe quedar en 3,0");

	/* Válvula a 10 Hz (firmware actual): planta derivada del banco de pruebas (30 % de apertura desinfla a 2 mmHg/s
	 * desde 160 mmHg -> k = 2 / (30 x sqrt(1,6)) = 0,053), tabla de 10 Hz, slew 15 %/s e I_LIMIT 40. La tabla es
	 * una estimación: se exige que el lazo llegue a la meta con la válvula entre 0,5x y 2x de lo supuesto. */
	printf("  -- valvula a 10 Hz (planta del banco, tabla y limites actuales)\n");
	g_tab = &TAB_10HZ;
	g_plant_k = 2.0f / (30.0f * sqrtf(1.6f));
	g_dp.slew_pct_s = 15.0f;
	g_dp.i_limit = 40.0f;
	/* x0,75 .. x2: con x0,5 la válvula ni abierta del todo alcanza 3 mmHg/s bajo ~100 mmHg (límite físico de la
	 * planta, no del lazo), y el banco ya midió el caudal real. */
	const float gs10[] = { 0.75f, 1.0f, 2.0f };

	for (unsigned i = 0; i < 3; i++) {
		defl_sim(gs10[i], 180.0f, &m, &sd, &mx, &dur);
		printf("  valvula x%.2f: tasa media real %.2f, rms de la tasa estimada %.2f, max en los primeros 6 s %.2f, %.0f s de 180 a 40 mmHg\n",
		       (double)gs10[i], (double)m, (double)sd, (double)mx, (double)dur);
		CHECK(fabsf(m - 3.0f) <= 0.2f, "10 Hz: la tasa media debe quedar en 3,0 +- 0,2 mmHg/s");
		CHECK(mx <= 4.5f, "10 Hz: sin sobrepaso fuerte de la tasa en la transición");
		CHECK(dur < 80.0f, "10 Hz: de 180 a 40 mmHg en menos de 80 s");
	}
	g_tab = &TAB_100HZ;
	g_plant_k = 0.25f;
	g_dp.slew_pct_s = 7.5f;
	g_dp.i_limit = 30.0f;

	/* Sin medición el duty no se mueve (válvula sellada al salir de la retención). */
	const nibp_defl_params_t dp = { 2.0f, 4.0f, 3.0f, 3.0f, 5.0f, 98.0f, 7.5f, 30.0f };
	nibp_defl_ctrl_t c;

	nibp_defl_init(&c, &dp, 98.0f);
	CHECK(nibp_defl_update(&c, false, 120.0f, 0.0f, 90.0f, 0.2f) == 98.0f, "sin medición el duty se mantiene");
	CHECK(fabsf(nibp_defl_update(&c, true, 120.0f, 0.0f, 90.0f, 0.2f) - 96.5f) < 0.01f,
	      "el duty baja como máximo 7,5 %%/s (1,5 %% en 200 ms)");
}

/* La estimación con la tasa del firmware (3 mmHg/s): menos latidos por mmHg que a 2,5, mismo método. */
static void test_rate3(void)
{
	printf("\n[3 mmHg/s] estimacion a la tasa de desinflado del firmware, 50-90 lpm\n");
	const float hrs[] = { 50.0f, 70.0f, 90.0f };

	for (unsigned i = 0; i < 3; i++) {
		scen_t s = { 180, 40, 3.0f, 93, 30, 24, 60, hrs[i] / 60.0f, 1.5f, 0 };
		nibp_est_result_t r;
		const nibp_est_status_t st = run(&s, &algo, &r, false, NULL, false);

		printf("  %.0f lpm: estado=%s %.1f/%.1f/%.1f (esp. %.1f/%.1f/%.1f) entradas=%u\n", (double)hrs[i],
		       nibp_est_status_str(st), (double)r.map_mmhg, (double)r.sbp_mmhg, (double)r.dbp_mmhg,
		       (double)s.map, (double)expect_sbp(&s), (double)expect_dbp(&s), (unsigned)r.n_entries);
		CHECK(st == NIBP_EST_OK, "lectura valida a 3 mmHg/s");
		CHECK(fabsf(r.sbp_mmhg - expect_sbp(&s)) <= 5.0f && fabsf(r.dbp_mmhg - expect_dbp(&s)) <= 5.0f,
		      "PAS/PAD a +-5 mmHg a 3 mmHg/s");
	}
}

int main(void)
{
	srand(12345);
	test_normal();
	test_hr_range();
	test_noise_smoothing();
	test_hypertensive();
	test_no_beats();
	test_first_beat_high();
	test_stopped_too_early();
	test_early_end();
	test_overflow();
	test_smooth3();
	test_slope_and_lp();
	test_deflate_controller();
	test_rate3();
	printf("\n%s (%d falla(s))\n", g_fail ? "FALLO" : "TODO OK", g_fail);
	return g_fail ? 1 : 0;
}
