#ifndef NIBP_HEALTH_H_
#define NIBP_HEALTH_H_

#include <stdbool.h>
#include <stdint.h>

/* ============================================================================
 *  nibp_health.h — Detector de fallas y memoria entre ciclos (Plan de cambios §4.7, paso 11).
 *
 *  Funciones PURAS: sin Zephyr, sin app_config.h, sin asignación dinámica. Todo el estado vive en las
 *  estructuras que pasa quien llama y todos los umbrales entran por nibp_health_params_t (nibp_control.c
 *  los arma desde app_config.h). Así compila y se prueba en el PC (tests/test_nibp_health.c) y se
 *  puede caracterizar con los registros crudos DC/AC de la SD sin tocar el firmware.
 *
 *  PRINCIPIO: la falla se decide sobre una CANTIDAD FÍSICA medida en una VENTANA, nunca sobre una
 *  muestra:
 *    - La pendiente sale de una regresión lineal por mínimos cuadrados sobre la ventana, con el
 *      tiempo real de cada muestra (idx0, en unidades de 250 Hz): una muestra perdida no sesga la pendiente.
 *    - La ventana debe traer al menos win_min_frac (80 %) de las muestras esperadas y ningún hueco de
 *      idx0 mayor que max_gap_samples; si no, se DESCARTA (no se juzga ni a favor ni en contra).
 *    - Dos criterios INDEPENDIENTES a la vez (pendiente de la regresión y ΔP entre el promedio de las
 *      primeras y de las últimas muestras), sostenidos durante toda la ventana.
 *    - Se comprueba la SALUD DEL SENSOR antes de culpar a un actuador (nibp_sensor_mon_t).
 *
 *  Convenciones de signo: las presiones son mmHg. Una TASA DE DESINFLADO es positiva cuando la presión
 *  BAJA (mmHg/s); la tasa de inflado es positiva cuando SUBE.
 *
 *  Memoria entre ciclos: por ciclo sano se guardan 6 métricas; las referencias de los umbrales son la
 *  MEDIANA de los últimos nibp_health_params_t.hist_n ciclos sanos y, mientras no haya historial
 *  suficiente (hist_min), los valores nominales de la caracterización (params.nominal).
 * ============================================================================ */

/* ---- Fallas -------------------------------------------------------------------------------- */
typedef enum {
	NIBP_FAULT_NONE = 0,
	NIBP_FAULT_SENSOR_ZERO,       /* cero del sensor fuera de 0 +- zero_window_mmhg */
	NIBP_FAULT_SENSOR_FROZEN,     /* DC y AC idénticas durante frozen_samples muestras seguidas */
	NIBP_FAULT_SENSOR_SATURATED,  /* DC en el tope del ADC durante sat_samples muestras seguidas */
	NIBP_FAULT_SENSOR_JUMP,       /* saltos imposibles entre muestras consecutivas */
	NIBP_FAULT_PUMP_NO_ADVANCE,   /* bomba sin avance (ventana de 1 a 4 s tras el arranque) */
	NIBP_FAULT_LEAK,              /* fuga en la retención con la bomba parada */
	NIBP_FAULT_VALVE_NO_RELEASE,  /* la válvula abierta no libera la presión (10 s tras abrir) */
	NIBP_FAULT_VALVE_NO_REGULATE, /* tasa fuera de banda con el duty saturado >= valve_sat_ms */
	NIBP_FAULT_COUNT
} nibp_fault_t;

/* Qué se midió cuando se disparó una falla (para el evento «falla confirmada» de la SD, §5.7). */
typedef struct {
	nibp_fault_t fault;
	float        v[3];   /* valores medidos, según la falla (ver cada monitor) */
} nibp_fault_info_t;

const char *nibp_fault_str(nibp_fault_t f);
bool        nibp_fault_is_sensor(nibp_fault_t f);

/* Resultado de un monitor de ventana. */
typedef enum {
	NIBP_MON_PENDING = 0,   /* la ventana todavía no terminó */
	NIBP_MON_OK,            /* ventana evaluada, sana */
	NIBP_MON_WARN,          /* anómala pero sin llegar a falla (se registra, no se aborta) */
	NIBP_MON_FAULT,         /* falla confirmada: ver nibp_fault_info_t */
	NIBP_MON_DISCARDED,     /* ventana inválida (huecos / pocas muestras): no se juzgó */
} nibp_mon_status_t;

/* ---- Métricas por ciclo y memoria ----------------------------------------------------------- */
enum {
	NIBP_M_INFLATE_RATE = 0,   /* mmHg/s, pendiente de la ventana de inflado */
	NIBP_M_LEAK,               /* mmHg/s, caída en la retención */
	NIBP_M_VENT_S,             /* s que tardó en llegar a vent_ok_mmhg tras abrir la válvula */
	NIBP_M_DEFLATE_RATE,       /* mmHg/s, tasa media del desinflado controlado */
	NIBP_M_ZERO,               /* mmHg, cero medido en el auto-cero */
	NIBP_M_PACK_V,             /* V, tensión del pack medida justo antes del ciclo */
	NIBP_M_COUNT
};

typedef struct {
	float v[NIBP_M_COUNT];     /* NAN = no medida en este ciclo */
} nibp_cycle_metrics_t;

void nibp_metrics_clear(nibp_cycle_metrics_t *m);   /* todo en NAN */

#define NIBP_HIST_MAX 16

typedef struct {
	nibp_cycle_metrics_t m[NIBP_HIST_MAX];
	uint8_t n;      /* ciclos guardados (<= cap) */
	uint8_t head;   /* próxima posición de escritura */
} nibp_hist_t;

/* ---- Parámetros ---------------------------------------------------------------------------- */
typedef struct {
	/* Base de tiempo */
	uint16_t sample_rate_hz;      /* 50 */
	uint16_t idx_per_s;           /* 250: unidades de idx0 por segundo */

	/* Ventanas */
	float    win_min_frac;        /* 0,8 */
	uint16_t max_gap_samples;     /* hueco máximo tolerado dentro de una ventana, en muestras de 50 Hz */

	/* Salud del sensor */
	float    zero_window_mmhg;    /* 30: |cero| máximo */
	float    zero_floor_mmhg;     /* cero mínimo (negativo): por debajo es un sensor desconectado (~0 V) */
	uint16_t frozen_samples;      /* 100 (2 s) */
	float    jump_mmhg;           /* 20 mmHg entre muestras de 20 ms */
	uint16_t jump_count;          /* 2 saltos en el ciclo */
	uint16_t sat_samples;         /* 5 */
	uint16_t dc_sat_code;         /* código DC desde el que se considera saturado */

	/* Bomba sin avance */
	float    pump_win_start_s;    /* 1 */
	float    pump_win_end_s;      /* 4 */
	float    pump_slope_frac;     /* 1/3 de la mediana sana */
	float    pump_min_dp_mmhg;    /* 10 */

	/* Fuga */
	float    leak_settle_s;       /* 0,2: se descarta el transitorio del paro de la bomba */
	float    leak_win_s;          /* 1 */
	float    leak_fault_mmhg_s;   /* 3: la fuga ya impide controlar la meta de 3 mmHg/s */
	float    leak_dp_frac;        /* 0,8: ΔP mínima = frac * umbral * ventana */

	/* Válvula no libera */
	float    vent_ok_mmhg;        /* 15 */
	float    vent_win_s;          /* 10 (<= NIBP_VENT_BLOCKS_MAX) */
	float    valve_min_dp_frac;   /* 0,5 de lo esperado */
	float    vent_mono_tol_mmhg;  /* 1: tolerancia de la bajada monótona entre bloques de 1 s */

	/* Válvula no regula */
	float    rate_min;            /* 2 mmHg/s */
	float    rate_max;            /* 4 mmHg/s */
	uint32_t valve_sat_ms;        /* 10000 */

	/* Historial */
	uint8_t  hist_n;              /* 10 (<= NIBP_HIST_MAX) */
	uint8_t  hist_min;            /* 3: con menos ciclos se usa el nominal */
	nibp_cycle_metrics_t nominal; /* valores de la caracterización para el arranque en frío */
} nibp_health_params_t;

/* ---- Ventana de regresión ------------------------------------------------------------------- */
#define NIBP_WIN_AVG_N 5   /* muestras de cada extremo para el ΔP */

typedef struct {
	bool     have;
	uint32_t first_idx, last_idx;
	uint16_t step;                 /* idx0 por muestra de 50 Hz (5) */
	uint16_t max_gap;
	bool     gap;                  /* hubo un hueco mayor que max_gap: ventana descartada */
	uint32_t n;
	float    sx, sxx, sy, sxy;     /* sumas de la regresión (x en muestras, y respecto de y0) */
	float    y0;
	float    head_sum;
	uint8_t  head_n;
	float    tail[NIBP_WIN_AVG_N];
	uint8_t  tail_pos, tail_n;
} nibp_win_t;

void  nibp_win_init(nibp_win_t *w, uint16_t idx_step, uint16_t max_gap_samples);
void  nibp_win_push(nibp_win_t *w, uint32_t idx0, float y);
/* true si no hubo huecos grandes y llegaron al menos min_frac * expected_samples muestras. */
bool  nibp_win_ok(const nibp_win_t *w, float expected_samples, float min_frac);
/* Pendiente de los mínimos cuadrados, en unidades por SEGUNDO (0 con < 2 muestras). */
float nibp_win_slope_per_s(const nibp_win_t *w, float fs_hz);
/* Promedio de las últimas muestras menos el de las primeras (positivo = sube). */
float nibp_win_change(const nibp_win_t *w);

/* ---- Salud del sensor ----------------------------------------------------------------------- */
typedef struct {
	const nibp_health_params_t *p;
	bool     armed;
	bool     have_last;
	uint16_t last_dc, last_ac;
	uint32_t same_run;
	uint32_t sat_run;
	float    last_p;
	uint16_t jumps;
} nibp_sensor_mon_t;

void nibp_sensor_mon_init(nibp_sensor_mon_t *m, const nibp_health_params_t *p);
/* Arma el monitor (al empezar a inflar): antes no se juzga congelamiento, saturación ni saltos. */
void nibp_sensor_mon_arm(nibp_sensor_mon_t *m);
/* `contiguous` = false si esta muestra viene tras un hueco de idx0 (no se compara el salto). Devuelve
 * NIBP_FAULT_NONE o la falla de sensor confirmada (v[0] = valor medido, v[1] = umbral). */
nibp_fault_t nibp_sensor_mon_feed(nibp_sensor_mon_t *m, uint16_t dc, uint16_t ac, float p_mmhg,
				  bool contiguous, nibp_fault_info_t *info);
/* Cero del auto-cero: NIBP_FAULT_NONE o NIBP_FAULT_SENSOR_ZERO (v[0] = cero, v[1] = límite superado). Falla si
 * |cero| > zero_window_mmhg o si cero < zero_floor_mmhg. */
nibp_fault_t nibp_health_check_zero(const nibp_health_params_t *p, float zero_mmhg,
				    nibp_fault_info_t *info);

/* ---- Bomba sin avance (ventana de pump_win_start_s a pump_win_end_s tras el arranque) -------- */
typedef struct {
	const nibp_health_params_t *p;
	nibp_win_t        w;
	bool              have_t0;
	uint32_t          t0_idx;
	float             ref_slope;     /* mmHg/s de referencia (mediana sana o nominal) */
	nibp_mon_status_t status;
	float             slope;         /* NAN si no se evaluó */
	float             dp;
} nibp_pump_mon_t;

void nibp_pump_mon_init(nibp_pump_mon_t *m, const nibp_health_params_t *p, float ref_slope_mmhg_s);
/* Una muestra desde el arranque de la bomba (el primer idx0 fija t = 0). Falla si la pendiente < frac *
 * referencia Y ΔP < pump_min_dp_mmhg. info.v = {pendiente, ΔP, referencia}. */
nibp_mon_status_t nibp_pump_mon_feed(nibp_pump_mon_t *m, uint32_t idx0, float p_mmhg,
				     nibp_fault_info_t *info);
/* La bomba se cortó antes de cerrar la ventana (objetivo alcanzado): no hay nada que juzgar. */
void nibp_pump_mon_cut_early(nibp_pump_mon_t *m);

/* ---- Fuga en la retención (bomba parada, válvula sellada) ----------------------------------- */
typedef struct {
	const nibp_health_params_t *p;
	nibp_win_t        w;
	bool              have_t0;
	uint32_t          t0_idx;
	nibp_mon_status_t status;
	float             leak_rate;     /* mmHg/s (positivo = cae); NAN si no se evaluó */
	float             dp;
} nibp_leak_mon_t;

void nibp_leak_mon_init(nibp_leak_mon_t *m, const nibp_health_params_t *p);
/* El primer idx0 es el instante de parada de la bomba. Se descartan leak_settle_s y se juzgan los
 * leak_win_s siguientes. info.v = {fuga, caída, umbral}. */
nibp_mon_status_t nibp_leak_mon_feed(nibp_leak_mon_t *m, uint32_t idx0, float p_mmhg,
				     nibp_fault_info_t *info);

/* ---- Válvula no libera (tras abrirla: fin del desinflado controlado) ------------------------ */
#define NIBP_VENT_BLOCKS_MAX 16

typedef struct {
	const nibp_health_params_t *p;
	float             p_open;        /* presión al abrir la válvula */
	bool              have_t0;
	uint32_t          t0_idx;
	nibp_mon_status_t status;
	uint8_t           below_run;
	uint32_t          n;
	float             blk_sum[NIBP_VENT_BLOCKS_MAX];
	uint16_t          blk_n[NIBP_VENT_BLOCKS_MAX];
	float             tail[NIBP_WIN_AVG_N];
	uint8_t           tail_pos, tail_n;
	float             vent_time_s;   /* NAN si no llegó a vent_ok_mmhg */
	float             drop, expected;
} nibp_vent_mon_t;

void nibp_vent_mon_init(nibp_vent_mon_t *m, const nibp_health_params_t *p, float p_open_mmhg);
/* OK en cuanto la presión queda <= vent_ok_mmhg durante 3 muestras seguidas. A los vent_win_s sin
 * lograrlo: FALLA si ΔP < valve_min_dp_frac * esperado Y la presión no baja monótonamente (bloques de
 * 1 s); WARN (vaciado lento) en cualquier otro caso. info.v = {ΔP, esperado, 1 si bajó monótona}. */
nibp_mon_status_t nibp_vent_mon_feed(nibp_vent_mon_t *m, uint32_t idx0, float p_mmhg,
				     nibp_fault_info_t *info);

/* ---- Válvula no regula (durante el desinflado controlado) ----------------------------------- */
typedef struct {
	const nibp_health_params_t *p;
	uint32_t sat_ms;
} nibp_reg_mon_t;

void nibp_reg_mon_init(nibp_reg_mon_t *m, const nibp_health_params_t *p);
/* Una vez por actualización del lazo (dt_ms entre llamadas). Cuenta tiempo SOLO mientras el duty está
 * saturado Y la tasa está fuera de banda en el sentido que el duty no puede corregir (en el máximo con
 * tasa > rate_max, o en el mínimo con tasa < rate_min). Un duty que corrige no cuenta. Falla a los
 * valve_sat_ms. info.v = {tasa, segundos saturado, 1 si el duty está en el máximo}. */
nibp_mon_status_t nibp_reg_mon_update(nibp_reg_mon_t *m, bool rate_valid, float rate_mmhg_s,
				      bool duty_at_min, bool duty_at_max, uint32_t dt_ms,
				      nibp_fault_info_t *info);

/* ---- Memoria entre ciclos ------------------------------------------------------------------- */
void    nibp_hist_reset(nibp_hist_t *h);
/* Solo se llama con ciclos SANOS. Se pisa el más viejo al llenar hist_n. */
void    nibp_hist_add(nibp_hist_t *h, const nibp_health_params_t *p, const nibp_cycle_metrics_t *m);
/* Ciclos con esa métrica medida (no NAN). */
uint8_t nibp_hist_count(const nibp_hist_t *h, int field);
/* Mediana de los valores medidos; NAN si no hay ninguno. */
float   nibp_hist_median(const nibp_hist_t *h, int field);
/* Referencia para un umbral: la mediana si hay >= hist_min valores, si no el nominal. */
float   nibp_hist_ref(const nibp_hist_t *h, const nibp_health_params_t *p, int field);

#endif /* NIBP_HEALTH_H_ */
