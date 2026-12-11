#include "nvs_thresholds.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/kvss/nvs.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <math.h>
#include <string.h>

/* PARTITION_ID() reemplaza a FIXED_PARTITION_ID() (obsoleta en el Zephyr/NCS de este proyecto). El respaldo
 * mantiene compilando versiones anteriores que aún no la traen. */
#ifndef PARTITION_ID
#define PARTITION_ID(label) FIXED_PARTITION_ID(label)
#endif

LOG_MODULE_REGISTER(nvs_thresholds, LOG_LEVEL_INF);

/* IDs de registro NVS: uno por umbral (float), el indicador de sesión (1 byte) y la versión de
 * esquema (1 byte). */
#define NVS_ID_HR_TACHY     1
#define NVS_ID_HR_BRADY     2
#define NVS_ID_SBP_HIGH     3
#define NVS_ID_DBP_HIGH     4
#define NVS_ID_SESSION      5   /* 1 = sesión en curso / terminada sin cierre ordenado */
#define NVS_ID_SBP_LOW      6
#define NVS_ID_BATT_LOW     7
#define NVS_ID_SCHEMA       8
#define NVS_ID_RESET_MARK   9   /* marca del supervisor del watchdog antes de un reinicio (reset_diag.c), 1 byte */
/* Parámetros del Modo Técnico (float). Sin registro guardado vale el valor por defecto. */
#define NVS_ID_TECH_VALVE_INV   10
#define NVS_ID_TECH_SBP_RATIO   11
#define NVS_ID_TECH_DBP_RATIO   12
#define NVS_ID_TECH_CAL_ZERO    13
#define NVS_ID_TECH_CAL_SPAN_MV 14
#define NVS_ID_TECH_CAL_SPAN_P  15
#define NVS_ID_TECH_NIBP_PERIOD 16

/* Cambiar este número invalida los umbrales guardados por un firmware con otro esquema. */
#define THRESHOLD_SCHEMA_VERSION  2U

static bool session_interrupted_at_boot;
static bool session_flag_stored;     /* último valor persistido (evita reescrituras idénticas) */
static bool nvs_ok;                  /* NVS montado: sin él los umbrales viven solo en RAM */

alarm_thresholds_t g_thresholds = {
	.hr_tachy_bpm  = DEFAULT_HR_TACHY_BPM,
	.hr_brady_bpm  = DEFAULT_HR_BRADY_BPM,
	.sbp_high_mmhg = DEFAULT_SBP_HIGH_MMHG,
	.dbp_high_mmhg = DEFAULT_DBP_HIGH_MMHG,
	.sbp_low_mmhg  = DEFAULT_SBP_LOW_MMHG,
	.batt_low_pct  = DEFAULT_BATT_LOW_PCT,
};

tech_params_t g_tech = {
	.valve_inverted  = (float)NIBP_VALVE_PWM_INVERTED,
	.sbp_ratio_pct   = NIBP_SBP_RATIO * 100.0f,
	.dbp_ratio_pct   = NIBP_DBP_RATIO * 100.0f,
	.cal_zero_mv     = (float)NIBP_CAL_ZERO_MV,
	.cal_span_mv     = (float)NIBP_CAL_SPAN_MV,
	.cal_span_mmhg   = (float)NIBP_CAL_SPAN_MMHG,
	.nibp_period_min = (float)NIBP_PERIOD_DAY_MIN,
};

/* Un umbral o parámetro: código BLE, registro NVS, variable en RAM, valor por defecto y rango aceptado
 * (el MISMO para lo que llega por Threshold_Setup y para lo que se lee de flash). */
typedef struct {
	uint8_t code;
	uint16_t id;
	float *shadow;
	float def;
	float lo;
	float hi;
} threshold_desc_t;

static const threshold_desc_t thr_table[] = {
	{ ALM_TAQUICARDIA, NVS_ID_HR_TACHY, &g_thresholds.hr_tachy_bpm,  DEFAULT_HR_TACHY_BPM,  60.0f, 250.0f },
	{ ALM_BRADICARDIA, NVS_ID_HR_BRADY, &g_thresholds.hr_brady_bpm,  DEFAULT_HR_BRADY_BPM,  20.0f, 100.0f },
	{ ALM_SBP_ALTA,    NVS_ID_SBP_HIGH, &g_thresholds.sbp_high_mmhg, DEFAULT_SBP_HIGH_MMHG, 80.0f, 250.0f },
	{ ALM_DBP_ALTA,    NVS_ID_DBP_HIGH, &g_thresholds.dbp_high_mmhg, DEFAULT_DBP_HIGH_MMHG, 30.0f, 150.0f },
	{ ALM_SBP_BAJA,    NVS_ID_SBP_LOW,  &g_thresholds.sbp_low_mmhg,  DEFAULT_SBP_LOW_MMHG,  40.0f, 120.0f },
	{ ALM_BATERIA_BAJA, NVS_ID_BATT_LOW, &g_thresholds.batt_low_pct, DEFAULT_BATT_LOW_PCT,   5.0f,  50.0f },
	/* Parámetros del Modo Técnico (sección de presión). */
	{ TECH_VALVE_INVERTED,  NVS_ID_TECH_VALVE_INV,   &g_tech.valve_inverted,
	  (float)NIBP_VALVE_PWM_INVERTED, 0.0f, 1.0f },
	{ TECH_SBP_RATIO_PCT,   NVS_ID_TECH_SBP_RATIO,   &g_tech.sbp_ratio_pct,
	  NIBP_SBP_RATIO * 100.0f, (float)TECH_RATIO_MIN_PCT, (float)TECH_RATIO_MAX_PCT },
	{ TECH_DBP_RATIO_PCT,   NVS_ID_TECH_DBP_RATIO,   &g_tech.dbp_ratio_pct,
	  NIBP_DBP_RATIO * 100.0f, (float)TECH_RATIO_MIN_PCT, (float)TECH_RATIO_MAX_PCT },
	{ TECH_CAL_ZERO_MV,     NVS_ID_TECH_CAL_ZERO,    &g_tech.cal_zero_mv,
	  (float)NIBP_CAL_ZERO_MV, 0.0f, 3000.0f },
	{ TECH_CAL_SPAN_MV,     NVS_ID_TECH_CAL_SPAN_MV, &g_tech.cal_span_mv,
	  (float)NIBP_CAL_SPAN_MV, 20.0f, 3300.0f },
	{ TECH_CAL_SPAN_MMHG,   NVS_ID_TECH_CAL_SPAN_P,  &g_tech.cal_span_mmhg,
	  (float)NIBP_CAL_SPAN_MMHG, 50.0f, 300.0f },
	{ TECH_NIBP_PERIOD_MIN, NVS_ID_TECH_NIBP_PERIOD, &g_tech.nibp_period_min,
	  (float)NIBP_PERIOD_DAY_MIN, (float)NIBP_PERIOD_MIN_ALLOWED, 60.0f },
};

/* Rango y entero. `!(x >= lo && x <= hi)` también rechaza NaN e infinitos. El intervalo de presión, además,
 * tiene que dividir a una hora (lo exige el calendario de nibp_sched.c): 5, 6, 10, 12, 15, 20, 30 o 60. */
static bool thr_valid_value(const threshold_desc_t *d, float v)
{
	if (!(v >= d->lo && v <= d->hi && v == floorf(v))) {
		return false;
	}
	if (d->code == TECH_NIBP_PERIOD_MIN && (60 % (int)v) != 0) {
		return false;
	}
	return true;
}

/* Los dos puntos de la recta del sensor no pueden coincidir ni cruzarse (pendiente positiva y finita). */
static bool tech_coherent(const tech_params_t *t)
{
	return t->cal_span_mv >= t->cal_zero_mv + (float)TECH_CAL_MIN_SPAN_MV;
}

float nvs_tech_mv_per_mmhg(void)
{
	const float zero = g_tech.cal_zero_mv;
	const float span_mv = g_tech.cal_span_mv;
	const float span_p = g_tech.cal_span_mmhg;

	/* La validación garantiza los dos límites; el respaldo cubre una lectura a medio cambiar desde otro hilo. */
	if (span_p < 1.0f || span_mv < zero + (float)TECH_CAL_MIN_SPAN_MV) {
		return NIBP_DC_MV_PER_MMHG;
	}
	return (span_mv - zero) / span_p;
}

static const threshold_desc_t *thr_find(uint8_t code)
{
	for (size_t i = 0; i < ARRAY_SIZE(thr_table); i++) {
		if (thr_table[i].code == code) {
			return &thr_table[i];
		}
	}
	return NULL;
}

/* Orden entre umbrales con los valores `t`: bradicardia < taquicardia y PAS baja < PAS alta. */
static bool thr_pairs_coherent(const alarm_thresholds_t *t)
{
	return (t->hr_brady_bpm < t->hr_tachy_bpm) && (t->sbp_low_mmhg < t->sbp_high_mmhg);
}

static struct nvs_fs g_nvs;

/* --- Hilo "Escritura Flash" (Sección "Tareas", item 7), prioridad baja:
 * desacopla la escritura NVS (que puede tomar varios ms) del hilo que la pide
 * (BLE al recibir un Threshold_Setup, session.c al cambiar la sesión). --- */
#define FLASH_WRITE_STACK_SIZE 1024
#define FLASH_WRITE_QUEUE_LEN  8

struct flash_write_req {
	uint16_t id;
	uint8_t len;
	union {
		float f;       /* umbrales */
		uint8_t b;     /* indicador de sesión, versión de esquema */
	} v;
};

K_MSGQ_DEFINE(g_flash_write_q, sizeof(struct flash_write_req), FLASH_WRITE_QUEUE_LEN, 4);
K_THREAD_STACK_DEFINE(flash_write_stack, FLASH_WRITE_STACK_SIZE);
static struct k_thread flash_write_tid;

static void flash_write_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct flash_write_req req;

	for (;;) {
		if (k_msgq_get(&g_flash_write_q, &req, K_FOREVER) == 0) {
			int rc = nvs_write(&g_nvs, req.id, &req.v, req.len);

			if (rc < 0) {
				LOG_WRN("nvs_write id=%u fallo rc=%d", req.id, rc);
			}
		}
	}
}

/* Carga un umbral persistido. Sin registro, o con un valor inválido (flash corrupta), se conserva el
 * valor por defecto ya cargado en la inicialización estática de g_thresholds. */
static void load_threshold(const threshold_desc_t *d)
{
	float tmp;
	int rc = nvs_read(&g_nvs, d->id, &tmp, sizeof(tmp));

	if (rc != (int)sizeof(tmp)) {
		return;
	}
	if (!thr_valid_value(d, tmp)) {
		LOG_WRN("Umbral 0x%02x persistido inválido (%.1f): se usa el valor por defecto",
			d->code, (double)tmp);
		return;
	}
	*d->shadow = tmp;
}

/* Registro de esquema ausente o distinto: los umbrales guardados no valen. Se borran (si no, al
 * siguiente arranque, con la versión ya escrita, volverían a cargarse) y se escribe la versión
 * actual. Corre en el arranque, antes del hilo de escritura: las operaciones son síncronas. */
static void schema_migrate(void)
{
	uint8_t ver = 0;
	const int rc = nvs_read(&g_nvs, NVS_ID_SCHEMA, &ver, sizeof(ver));

	if (rc == (int)sizeof(ver) && ver == THRESHOLD_SCHEMA_VERSION) {
		return;
	}

	LOG_WRN("Esquema de umbrales en flash ausente o distinto (%d): se ignoran los valores guardados",
		(rc == (int)sizeof(ver)) ? (int)ver : -1);
	for (size_t i = 0; i < ARRAY_SIZE(thr_table); i++) {
		(void)nvs_delete(&g_nvs, thr_table[i].id);
	}
	(void)nvs_delete(&g_nvs, NVS_ID_SESSION);

	ver = (uint8_t)THRESHOLD_SCHEMA_VERSION;
	if (nvs_write(&g_nvs, NVS_ID_SCHEMA, &ver, sizeof(ver)) < 0) {
		LOG_WRN("No se pudo escribir la versión de esquema de umbrales");
	}
}

void nvs_thresholds_init(void)
{
	const struct flash_area *fa;
	int rc = flash_area_open(PARTITION_ID(storage_partition), &fa);

	if (rc != 0) {
		LOG_ERR("No se pudo abrir la partición NVS (rc=%d)", rc);
		return;
	}

	g_nvs.flash_device = fa->fa_dev;
	g_nvs.offset = fa->fa_off;

	struct flash_pages_info info;

	rc = flash_get_page_info_by_offs(g_nvs.flash_device, g_nvs.offset, &info);
	if (rc != 0) {
		LOG_ERR("No se pudo obtener info de páginas de flash (rc=%d)", rc);
		return;
	}

	g_nvs.sector_size = info.size;
	/* La cantidad de sectores se deriva del tamaño real de la partición (un valor fijo
	 * escribiría fuera de ella si es más chica y desperdiciaría espacio si es más grande). */
	g_nvs.sector_count = fa->fa_size / info.size;
	if (g_nvs.sector_count < 2U) {
		LOG_ERR("storage_partition demasiado chica para NVS (%u B)", (unsigned)fa->fa_size);
		return;
	}

	rc = nvs_mount(&g_nvs);
	if (rc != 0) {
		LOG_ERR("nvs_mount fallo (rc=%d)", rc);
		return;
	}

	nvs_ok = true;
	schema_migrate();

	for (size_t i = 0; i < ARRAY_SIZE(thr_table); i++) {
		load_threshold(&thr_table[i]);
	}

	/* Cada umbral es válido por separado, pero las parejas deben ser coherentes. */
	if (!thr_pairs_coherent(&g_thresholds) || !tech_coherent(&g_tech)) {
		LOG_WRN("Valores persistidos incoherentes (brady %.0f / tachy %.0f, PAS baja %.0f / "
			"PAS alta %.0f, calibración %.0f -> %.0f mV): se usan los valores por defecto",
			(double)g_thresholds.hr_brady_bpm, (double)g_thresholds.hr_tachy_bpm,
			(double)g_thresholds.sbp_low_mmhg, (double)g_thresholds.sbp_high_mmhg,
			(double)g_tech.cal_zero_mv, (double)g_tech.cal_span_mv);
		for (size_t i = 0; i < ARRAY_SIZE(thr_table); i++) {
			*thr_table[i].shadow = thr_table[i].def;
		}
	}

	uint8_t sess = 0;

	if (nvs_read(&g_nvs, NVS_ID_SESSION, &sess, sizeof(sess)) != (int)sizeof(sess)) {
		sess = 0;
	}
	session_interrupted_at_boot = (sess == 1U);
	session_flag_stored = session_interrupted_at_boot;

	LOG_INF("Umbrales cargados: tachy=%.0f brady=%.0f sbp_alta=%.0f pad_alta=%.0f sbp_baja=%.0f "
		"bateria=%.0f%%",
		(double)g_thresholds.hr_tachy_bpm, (double)g_thresholds.hr_brady_bpm,
		(double)g_thresholds.sbp_high_mmhg, (double)g_thresholds.dbp_high_mmhg,
		(double)g_thresholds.sbp_low_mmhg, (double)g_thresholds.batt_low_pct);
	LOG_INF("Modo técnico: válvula %s, umbrales PAS %.0f %% / PAD %.0f %%, sensor %.0f mV = 0 mmHg y "
		"%.0f mV = %.0f mmHg (%.4f mV/mmHg), presión de día cada %.0f min",
		(g_tech.valve_inverted != 0.0f) ? "invertida" : "normal",
		(double)g_tech.sbp_ratio_pct, (double)g_tech.dbp_ratio_pct, (double)g_tech.cal_zero_mv,
		(double)g_tech.cal_span_mv, (double)g_tech.cal_span_mmhg, (double)nvs_tech_mv_per_mmhg(),
		(double)g_tech.nibp_period_min);
	if (session_interrupted_at_boot) {
		LOG_WRN("La sesión anterior terminó sin cierre ordenado (reinicio inesperado)");
	}

	k_thread_create(&flash_write_tid, flash_write_stack, FLASH_WRITE_STACK_SIZE,
			flash_write_thread, NULL, NULL, NULL,
			PRIO_STORAGE_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&flash_write_tid, "flash_write");
}

int nvs_reset_mark_store(uint8_t mark)
{
	if (!nvs_ok) {
		return -ENODEV;
	}
	const int rc = nvs_write(&g_nvs, NVS_ID_RESET_MARK, &mark, sizeof(mark));

	return (rc < 0) ? rc : 0;
}

int nvs_reset_mark_take(uint8_t *mark)
{
	if (!nvs_ok) {
		return -ENODEV;
	}
	if (nvs_read(&g_nvs, NVS_ID_RESET_MARK, mark, sizeof(*mark)) != (int)sizeof(*mark)) {
		return -ENOENT;
	}
	(void)nvs_delete(&g_nvs, NVS_ID_RESET_MARK);
	return 0;
}

void nvs_reset_mark_clear(void)
{
	uint8_t m;

	(void)nvs_reset_mark_take(&m);
}

bool nvs_session_interrupted_at_boot(void)
{
	return session_interrupted_at_boot;
}

void nvs_session_store(bool active)
{
	if (!nvs_ok || active == session_flag_stored) {
		return;   /* sin NVS, o ya está persistido: no se desgasta la flash */
	}

	struct flash_write_req req = { .id = NVS_ID_SESSION, .len = sizeof(uint8_t),
				       .v.b = active ? 1U : 0U };

	if (k_msgq_put(&g_flash_write_q, &req, K_NO_WAIT) != 0) {
		LOG_WRN("Cola de escritura Flash llena, no se persistió el indicador de sesión");
		return;
	}
	session_flag_stored = active;
}

int nvs_thresholds_set(uint8_t alarm_code, float value)
{
	const threshold_desc_t *d = thr_find(alarm_code);

	if (d == NULL) {
		LOG_WRN("Threshold_Setup con código no soportado: 0x%02x", alarm_code);
		return -EINVAL;
	}

	/* Un Threshold_Setup con NaN, decimales o un valor absurdo (paquete corrupto o error en el modo
	 * técnico) dejaría las alarmas permanentemente disparadas o mudas, y quedaría persistido. */
	if (!thr_valid_value(d, value)) {
		LOG_WRN("Threshold_Setup 0x%02x inválido (%.2f: debe ser un entero en [%.0f, %.0f]): ignorado",
			alarm_code, (double)value, (double)d->lo, (double)d->hi);
		return -EINVAL;
	}

	/* Orden entre umbrales, con el valor nuevo en lugar del actual. */
	alarm_thresholds_t trial = g_thresholds;

	switch (alarm_code) {
	case ALM_TAQUICARDIA:    trial.hr_tachy_bpm = value;  break;
	case ALM_BRADICARDIA:    trial.hr_brady_bpm = value;  break;
	case ALM_SBP_ALTA:       trial.sbp_high_mmhg = value; break;
	case ALM_SBP_BAJA:       trial.sbp_low_mmhg = value;  break;
	default: break;
	}
	if (!thr_pairs_coherent(&trial)) {
		LOG_WRN("Threshold_Setup 0x%02x = %.0f rechazado: rompe el orden entre umbrales "
			"(brady < tachy, PAS baja < PAS alta)", alarm_code, (double)value);
		return -EINVAL;
	}

	/* Recta del sensor de presión, con el valor nuevo en lugar del actual. */
	tech_params_t tech_trial = g_tech;

	switch (alarm_code) {
	case TECH_CAL_ZERO_MV:   tech_trial.cal_zero_mv = value; break;
	case TECH_CAL_SPAN_MV:   tech_trial.cal_span_mv = value; break;
	default: break;
	}
	if (!tech_coherent(&tech_trial)) {
		LOG_WRN("Threshold_Setup 0x%02x = %.0f rechazado: el punto alto de la calibración debe quedar al "
			"menos %d mV sobre el cero", alarm_code, (double)value, TECH_CAL_MIN_SPAN_MV);
		return -EINVAL;
	}

	/* 1) Actualiza el shadow en RAM de inmediato: el hilo de Análisis
	 *    (250 Hz) y el de NIBP consultan solo esta copia. */
	*d->shadow = value;

	/* 2) Encola la persistencia asíncrona a NVS, sin bloquear al
	 *    llamador (hilo BLE). */
	if (nvs_ok) {
		struct flash_write_req req = { .id = d->id, .len = sizeof(float), .v.f = value };

		if (k_msgq_put(&g_flash_write_q, &req, K_NO_WAIT) != 0) {
			LOG_WRN("Cola de escritura Flash llena, se descarta persistencia (RAM ya actualizada)");
		}
	}

	return 0;
}
