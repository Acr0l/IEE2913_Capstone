/* Umbrales y parámetros del Modo Técnico (nvs_thresholds.c REAL) con la NVS simulada en RAM.
 * Comprueba los valores por defecto, qué acepta y qué rechaza Threshold_Setup para los códigos 0x40..0x46
 * (polaridad de la válvula, umbrales oscilométricos, recta mV/mmHg del sensor, intervalo de presión) y que lo
 * aceptado sobrevive a un reinicio. El Nodo tiene la misma tabla (Nodo/src/alarm_table.cpp).
 *   make -C tests tech */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include "app_config.h"

int stub_log_enabled;
int64_t stub_now_ms;
const struct device stub_spi_dev;

/* ---- NVS y flash simuladas ---- */
#include <zephyr/kvss/nvs.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/drivers/flash.h>
static struct { int used; size_t len; uint8_t d[8]; } rec[64];
int nvs_mount(struct nvs_fs *fs) { (void)fs; return 0; }
int nvs_read(struct nvs_fs *fs, uint16_t id, void *data, size_t len)
{
	(void)fs;
	if (id >= 64 || !rec[id].used) { return -ENOENT; }
	memcpy(data, rec[id].d, (len < rec[id].len) ? len : rec[id].len);
	return (int)rec[id].len;
}
int nvs_write(struct nvs_fs *fs, uint16_t id, const void *data, size_t len)
{
	(void)fs;
	if (id >= 64 || len > 8) { return -EINVAL; }
	rec[id].used = 1; rec[id].len = len; memcpy(rec[id].d, data, len);
	return (int)len;
}
int nvs_delete(struct nvs_fs *fs, uint16_t id) { (void)fs; if (id < 64) { rec[id].used = 0; } return 0; }
static const struct flash_area fa0 = { &stub_spi_dev, 0, 32768 };
int flash_area_open(uint8_t id, const struct flash_area **fa) { (void)id; *fa = &fa0; return 0; }
int flash_get_page_info_by_offs(const struct device *d, long o, struct flash_pages_info *i)
{ (void)d; (void)o; i->size = 4096; return 0; }

#include "../nvs_thresholds.c"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("  FALLA: " __VA_ARGS__); printf("\n"); } \
			   else { printf("  ok: " __VA_ARGS__); printf("\n"); } } while (0)

/* Lo que haría el hilo «Escritura Flash»: vacía la cola hacia la NVS. */
static void drain_flash_queue(void)
{
	struct flash_write_req req;

	while (k_msgq_get(&g_flash_write_q, &req, K_NO_WAIT) == 0) {
		(void)nvs_write(&g_nvs, req.id, &req.v, req.len);
	}
}
static int set(uint8_t code, float v)
{
	const int rc = nvs_thresholds_set(code, v);

	drain_flash_queue();
	return rc;
}

int main(void)
{
	nvs_thresholds_init();

	printf("valores por defecto\n");
	CHECK(g_tech.valve_inverted == (float)NIBP_VALVE_PWM_INVERTED && g_tech.sbp_ratio_pct == 70.0f &&
	      g_tech.dbp_ratio_pct == 65.0f, "válvula %s, umbrales 70 %% y 65 %%", g_tech.valve_inverted ? "invertida" : "normal");
	CHECK(g_tech.cal_zero_mv == 80.0f && g_tech.cal_span_mv == 350.0f && g_tech.cal_span_mmhg == 190.0f,
	      "recta: 80 mV = 0 mmHg y 350 mV = 190 mmHg");
	CHECK(fabsf(nvs_tech_mv_per_mmhg() - 270.0f / 190.0f) < 1e-5f, "pendiente %.4f mV/mmHg", (double)nvs_tech_mv_per_mmhg());
	CHECK(g_tech.nibp_period_min == 15.0f, "presión de día cada 15 min");

	printf("polaridad de la válvula (0x40)\n");
	CHECK(set(TECH_VALVE_INVERTED, 0) == 0 && g_tech.valve_inverted == 0.0f, "0 = normal: aceptado");
	CHECK(set(TECH_VALVE_INVERTED, 1) == 0 && g_tech.valve_inverted == 1.0f, "1 = invertida: aceptado");
	CHECK(set(TECH_VALVE_INVERTED, 2) != 0 && set(TECH_VALVE_INVERTED, 0.5f) != 0 && g_tech.valve_inverted == 1.0f,
	      "2 y 0,5: rechazados, no cambia nada");

	printf("umbrales del método oscilométrico (0x41, 0x42)\n");
	CHECK(set(TECH_SBP_RATIO_PCT, 55) == 0 && g_tech.sbp_ratio_pct == 55.0f, "sistólico 55 %%: aceptado");
	CHECK(set(TECH_DBP_RATIO_PCT, 80) == 0 && g_tech.dbp_ratio_pct == 80.0f, "diastólico 80 %%: aceptado");
	CHECK(set(TECH_SBP_RATIO_PCT, 29) != 0 && set(TECH_SBP_RATIO_PCT, 96) != 0 && set(TECH_DBP_RATIO_PCT, 65.5f) != 0 &&
	      set(TECH_DBP_RATIO_PCT, NAN) != 0, "29, 96, 65,5 y NaN: rechazados");
	CHECK(g_tech.sbp_ratio_pct == 55.0f && g_tech.dbp_ratio_pct == 80.0f, "los valores anteriores siguen vigentes");

	printf("recta mV/mmHg del sensor (0x43, 0x44, 0x45)\n");
	CHECK(set(TECH_CAL_ZERO_MV, 0) == 0 && fabsf(nvs_tech_mv_per_mmhg() - 350.0f / 190.0f) < 1e-5f,
	      "cero en 0 mV: %.4f mV/mmHg", (double)nvs_tech_mv_per_mmhg());
	CHECK(set(TECH_CAL_SPAN_MMHG, 180) == 0 && set(TECH_CAL_SPAN_MV, 300) == 0 && set(TECH_CAL_ZERO_MV, 80) == 0 &&
	      fabsf(nvs_tech_mv_per_mmhg() - 220.0f / 180.0f) < 1e-5f, "80 mV / 300 mV / 180 mmHg: %.4f mV/mmHg",
	      (double)nvs_tech_mv_per_mmhg());
	CHECK(set(TECH_CAL_ZERO_MV, 290) != 0 && g_tech.cal_zero_mv == 80.0f,
	      "cero en 290 mV con el punto alto en 300 mV: rechazado (menos de %d mV de separación)", TECH_CAL_MIN_SPAN_MV);
	CHECK(set(TECH_CAL_SPAN_MV, 90) != 0 && g_tech.cal_span_mv == 300.0f, "punto alto en 90 mV con el cero en 80: rechazado");
	CHECK(set(TECH_CAL_ZERO_MV, 280) == 0, "cero en 280 mV (20 mV bajo el punto alto): aceptado");
	CHECK(set(TECH_CAL_SPAN_MMHG, 49) != 0 && set(TECH_CAL_SPAN_MMHG, 301) != 0 && set(TECH_CAL_SPAN_MV, 3301) != 0 &&
	      set(TECH_CAL_ZERO_MV, -1) != 0, "fuera de rango: rechazados");
	CHECK(nvs_tech_mv_per_mmhg() > 0.0f, "la pendiente nunca queda en cero ni negativa (%.4f)", (double)nvs_tech_mv_per_mmhg());

	printf("intervalo de presión de día (0x46)\n");
	{
		static const int good[] = { 5, 6, 10, 12, 15, 20, 30, 60 };
		static const int bad[] = { 0, 1, 2, 3, 4, 7, 8, 9, 14, 25, 45, 61, 120 };
		int ok_good = 1, ok_bad = 1;

		for (size_t i = 0; i < ARRAY_SIZE(good); i++) {
			ok_good &= (set(TECH_NIBP_PERIOD_MIN, (float)good[i]) == 0 && g_tech.nibp_period_min == (float)good[i]);
		}
		for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
			ok_bad &= (set(TECH_NIBP_PERIOD_MIN, (float)bad[i]) != 0);
		}
		CHECK(ok_good, "5, 6, 10, 12, 15, 20, 30 y 60 min: aceptados");
		CHECK(ok_bad && g_tech.nibp_period_min == 60.0f, "los que no dividen a una hora o bajan de 5 min: rechazados");
		CHECK(set(TECH_NIBP_PERIOD_MIN, 20) == 0, "queda en 20 min");
	}

	printf("códigos\n");
	CHECK(set(0x47, 1) != 0 && set(0x3F, 1) != 0, "0x3F y 0x47 no existen: rechazados");
	CHECK(set(0x06, 1) != 0, "0x06 (la alarma manual, eliminada) no tiene umbral");
	CHECK(set(ALM_TAQUICARDIA, 140) == 0 && g_thresholds.hr_tachy_bpm == 140.0f, "los umbrales de alarma siguen funcionando");
	CHECK(set(ALM_BRADICARDIA, 150) != 0, "y su orden también (bradicardia 150 con taquicardia 140: rechazado)");

	printf("persistencia: reinicio del Holter\n");
	g_tech = (tech_params_t){ 1, 70, 65, 80, 350, 190, 15 };
	g_thresholds.hr_tachy_bpm = DEFAULT_HR_TACHY_BPM;
	nvs_thresholds_init();
	CHECK(g_tech.valve_inverted == 1.0f && g_tech.sbp_ratio_pct == 55.0f && g_tech.dbp_ratio_pct == 80.0f,
	      "polaridad y umbrales recuperados de flash");
	CHECK(g_tech.cal_zero_mv == 280.0f && g_tech.cal_span_mv == 300.0f && g_tech.cal_span_mmhg == 180.0f,
	      "recta recuperada de flash");
	CHECK(g_tech.nibp_period_min == 20.0f && g_thresholds.hr_tachy_bpm == 140.0f, "intervalo y umbral de alarma recuperados");

	printf("flash con una recta incoherente: se vuelve a los valores por defecto\n");
	{
		const float z = 400.0f;   /* cero por encima del punto alto guardado (300 mV) */

		(void)nvs_write(&g_nvs, NVS_ID_TECH_CAL_ZERO, &z, sizeof(z));
		nvs_thresholds_init();
		CHECK(g_tech.cal_zero_mv == 80.0f && g_tech.cal_span_mv == 350.0f && g_tech.cal_span_mmhg == 190.0f &&
		      g_tech.nibp_period_min == 15.0f, "recta e intervalo por defecto");
	}

	printf("%s\n", g_fail ? "test_tech_params: FALLA" : "test_tech_params: OK");
	return g_fail ? 1 : 0;
}
