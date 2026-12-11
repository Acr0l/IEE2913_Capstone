#ifndef NIBP_ALGO_H_
#define NIBP_ALGO_H_

#include <stdbool.h>
#include <stdint.h>

/* ============================================================================
 *  nibp_algo.h — Algoritmo oscilométrico online (Plan de cambios §4.6, paso 7).
 *
 *  Funciones PURAS: sin Zephyr, sin app_config.h, sin estado global, sin asignación dinámica.
 *  Todo el estado vive en las estructuras que pasa quien llama, y todos los parámetros entran
 *  por argumento. Por eso nibp_algo.c compila y se prueba en el PC con gcc (tests/test_nibp_algo.c)
 *  usando registros DC/AC crudos de la SD o envolventes sintéticas.
 *
 *  Método (informe, "Procesamiento Online"):
 *    1) Extremos locales de la AC filtrada (0,5-5 Hz): cambio de signo de la pendiente, con
 *       separación mínima entre extremos (0,2 s) y descartando amplitudes < min_amp.
 *    2) Amplitud = |diferencia| entre dos extremos consecutivos de signo opuesto (una MEDIA
 *       oscilación). Cada entrada de la envolvente guarda esa amplitud y la presión de manga
 *       (suavizada) en el extremo que cierra el par.
 *    3) PAM = presión en la amplitud máxima.
 *    4) PAS = primer punto de la rama de alta presión (antes del máximo, en orden temporal del
 *       desinflado) con A/Amáx >= sbp_ratio (0,70); PAD = primer punto posterior al máximo con
 *       A/Amáx <= dbp_ratio (0,65).
 *
 *  Plausibilidad: NO hay valores por defecto. Si falta
 *  cualquier cruce, o no se cumplen los mínimos de latidos/puntos/orden/presión de pulso, la
 *  lectura es INVÁLIDA y nibp_algo_estimate() devuelve el motivo.
 *
 *  Nota sobre "latidos": cada entrada de la envolvente es media oscilación, así que un latido
 *  son 2 entradas. Los umbrales en latidos se convierten con 2 entradas por latido.
 *
 *  Almacén compacto: 4 B por entrada (amplitud u16 en 1/4 de cuenta ADC + presión u16 x10 mmHg),
 *  NIBP_ALGO_MAX_ENTRIES = 400 -> 1,6 KB. Si se llena, se deja de
 *  registrar (flag overflow) y el ciclo se evalúa con lo acumulado.
 * ============================================================================ */

#define NIBP_ALGO_MAX_ENTRIES   400
#define NIBP_ALGO_AMP_SCALE     4.0f      /* amp_q = amplitud [cuentas ADC] * 4 */
#define NIBP_ALGO_SLOPE_MAX     160       /* capacidad de la ventana de regresión (3 s a 50 Hz = 150) */

/* ---- Envolvente ------------------------------------------------------------------------- */
typedef struct {
	uint16_t amp_q;   /* amplitud pico a pico de la media oscilación, 1/4 de cuenta ADC */
	uint16_t p_x10;   /* presión de manga en el extremo, mmHg x 10 */
} nibp_env_entry_t;

typedef struct {
	nibp_env_entry_t e[NIBP_ALGO_MAX_ENTRIES];
	uint16_t count;
	bool     overflow;          /* se llenó el almacén: se dejó de registrar */

	/* Parámetros fijados en init. */
	float    min_amp;           /* amplitud mínima aceptada, cuentas ADC */
	uint16_t min_sep;           /* separación mínima entre extremos, muestras */

	/* Estado del detector de extremos. */
	uint32_t n;                 /* muestras recibidas */
	float    last_ac;
	float    last_cuff;
	int8_t   last_slope_sign;   /* +1 subiendo, -1 bajando, 0 sin definir */
	bool     have_prev;         /* hay un extremo previo aceptado */
	int8_t   prev_type;         /* +1 máximo, -1 mínimo */
	float    prev_val;
	uint32_t prev_n;            /* índice de muestra del extremo previo */
} nibp_algo_t;

void nibp_algo_init(nibp_algo_t *a, float min_amp_counts, uint16_t min_sep_samples);

/* Una muestra (50 Hz): AC ya filtrada y presión de manga SUAVIZADA en mmHg. Devuelve true si
 * esta muestra cerró una entrada nueva de la envolvente. */
bool nibp_algo_feed(nibp_algo_t *a, float ac_filtered, float cuff_mmhg);

/* ---- Estimación -------------------------------------------------------------------------- */
typedef struct {
	float    sbp_ratio;          /* 0,70 */
	float    dbp_ratio;          /* 0,65 */
	uint8_t  smooth_n;           /* suavizado de la envolvente (media centrada de n puntos); 1 = sin suavizar */
	uint16_t min_beats;          /* latidos mínimos (8) -> 2*min_beats entradas */
	uint8_t  min_side_points;    /* puntos mínimos a cada lado del máximo (3) */
	float    pp_min_mmhg;        /* presión de pulso mínima (15) */
	float    pp_max_mmhg;        /* presión de pulso máxima (120) */
} nibp_est_params_t;

typedef enum {
	NIBP_EST_OK = 0,
	NIBP_EST_FEW_BEATS,          /* menos de min_beats latidos */
	NIBP_EST_NO_PEAK,            /* no hay amplitud máxima > 0 */
	NIBP_EST_FEW_BEFORE,         /* < min_side_points puntos antes del máximo */
	NIBP_EST_FEW_AFTER,          /* < min_side_points puntos después del máximo */
	NIBP_EST_NO_SBP_CROSS,       /* sin cruce de PAS (o el primer punto ya superaba el 70 %) */
	NIBP_EST_NO_DBP_CROSS,       /* sin cruce de PAD */
	NIBP_EST_BAD_ORDER,          /* no se cumple PAD < PAM < PAS */
	NIBP_EST_BAD_PULSE_PRESSURE, /* presión de pulso fuera de [pp_min, pp_max] */
} nibp_est_status_t;

typedef struct {
	float    map_mmhg, sbp_mmhg, dbp_mmhg;   /* solo válidos si el estado es NIBP_EST_OK */
	float    max_amp;                         /* amplitud máxima (cuentas ADC, suavizada) */
	uint16_t n_entries;
	uint16_t max_idx;
	bool     first_beat_high;                 /* el primer punto ya estaba en >= sbp_ratio: el inflado
	                                           * quedó bajo (el siguiente debe subir). Se informa también
	                                           * cuando la lectura es inválida. */
} nibp_est_result_t;

/* `out` se llena siempre que se llegó a localizar el máximo (para first_beat_high y diagnóstico). */
nibp_est_status_t nibp_algo_estimate(const nibp_algo_t *a, const nibp_est_params_t *p,
				     nibp_est_result_t *out);

/* Texto corto del motivo, para el log y el evento de la SD. */
const char *nibp_est_status_str(nibp_est_status_t s);

/* Término temprano del desinflado (§4.4): true si las últimas 2*`beats` entradas (5 latidos) están
 * todas bajo frac * Amáx (0,40) Y la lectura ya sería VÁLIDA con lo acumulado. La segunda condición
 * evita cortar al principio, cuando todas las amplitudes son pequeñas. */
bool nibp_algo_early_end(const nibp_algo_t *a, const nibp_est_params_t *p, float frac,
			 uint16_t beats);

/* ---- Utilitarios de señal (puros, para el lazo de desinflado) ----------------------------- */

/* Pasabajos RC de 1er orden (suavizado de la presión de manga, ~0,3 Hz). */
typedef struct {
	float alpha;
	float y;
	bool  init;
} nibp_lp_t;

void  nibp_lp_init(nibp_lp_t *f, float cutoff_hz, float sample_rate_hz);
float nibp_lp_apply(nibp_lp_t *f, float x);   /* la primera muestra inicializa el estado */

/* Ventana deslizante con regresión lineal (tasa de desinflado). */
typedef struct {
	float    y[NIBP_ALGO_SLOPE_MAX];
	uint16_t cap;     /* tamaño de ventana en muestras (<= NIBP_ALGO_SLOPE_MAX) */
	uint16_t n;       /* muestras válidas almacenadas (<= cap) */
	uint16_t head;    /* próxima posición de escritura */
} nibp_slope_t;

void  nibp_slope_init(nibp_slope_t *s, uint16_t window_samples);
void  nibp_slope_reset(nibp_slope_t *s);
void  nibp_slope_push(nibp_slope_t *s, float y);
bool  nibp_slope_full(const nibp_slope_t *s);
/* Pendiente de la recta de mínimos cuadrados, en unidades por MUESTRA (0 si hay < 2 muestras). */
float nibp_slope_per_sample(const nibp_slope_t *s);
/* Recta completa: pendiente por muestra y valor de la recta en la ÚLTIMA muestra (estimación de la presión
 * actual sin el retardo de un pasabajos). false si hay < 2 muestras. */
bool  nibp_slope_fit(const nibp_slope_t *s, float *slope_per_sample, float *end_value);

/* ---- Controlador del desinflado (PI sobre la tasa; plan §4.4) ------------------------------------
 *  duty = duty0(P^) + kp * e_r + ki * (P_ref - P^),   e_r = r - r_ref
 *  P_ref baja a la tasa de referencia r_ref, que sube de 0 a rate_target en softstart_s (arranque suave);
 *  P_ref - P^ es la integral exacta de e_r (término I sin acumular ruido de la tasa). El duty se limita a
 *  [duty_min, duty_max] y su cambio a slew_pct_s. Anti-windup: |P_ref - P^| <= i_limit / ki y, con el
 *  comando fuera de [duty_min, duty_max], P_ref no se aleja de P^ en el sentido de la saturación. La tabla duty0 la pone quien llama
 *  (feedforward ya evaluado). Puro: se prueba en el PC con un modelo de manga (tests/test_nibp_algo.c). */
typedef struct {
	float kp, ki;              /* %/(mmHg/s), %/mmHg */
	float rate_target;         /* mmHg/s */
	float softstart_s;
	float duty_min, duty_max;  /* % sellado */
	float slew_pct_s;
	float i_limit;             /* % */
} nibp_defl_params_t;

typedef struct {
	nibp_defl_params_t p;
	float duty;                /* último duty ordenado, % sellado */
	float p_ref;               /* presión de referencia, mmHg */
	float t;                   /* s desde la primera actualización con medición */
	bool  started;             /* ya hubo una medición válida */
	float r_ref;               /* última tasa de referencia */
	float e_rate, e_int;       /* últimos errores (diagnóstico) */
} nibp_defl_ctrl_t;

void  nibp_defl_init(nibp_defl_ctrl_t *c, const nibp_defl_params_t *p, float duty_initial);
/* Una actualización cada dt_s. ready = la ventana de la tasa tiene muestras suficientes; sin ella el duty se
 * mantiene (válvula sellada al salir de la retención). Devuelve el duty nuevo. */
float nibp_defl_update(nibp_defl_ctrl_t *c, bool ready, float p_hat, float rate, float duty0, float dt_s);

#endif /* NIBP_ALGO_H_ */
