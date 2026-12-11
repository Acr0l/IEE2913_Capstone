/* Prueba en el PC de la instrumentación de latencia del hilo SD en el BUILD DE PRUEBA (CONFIG_HOLTER_TEST):
 * storage_sd.c se compila con el flag encendido y test_instr_sd_frame() se reemplaza por un registro.
 * Comprueba la definición de PROTOCOLO_VALIDACION.md §4:
 *   L_SD = t(fs_write de la trama terminado) - t(se encoló el ítem que COMPLETÓ la trama)
 * medida SOLO en tramas completas (ECG de 250 muestras; presión llena o cerrada por la marca de fin de ciclo),
 * nunca en las parciales por hueco o por tiempo (esas esperan a propósito).
 *   make -C tests sdinstr */
#define CONFIG_HOLTER_TEST 1
#include "../storage_sd.c"

#include <assert.h>
#include <stdlib.h>

/* ---- lo que storage_sd.c toma de otros módulos ---- */
telemetry_t g_telemetry;
K_MUTEX_DEFINE(g_telemetry_mutex);
alarm_thresholds_t g_thresholds = { 120, 40, 180, 110, 90, 15 };
/* Parámetros del Modo Técnico (nvs_thresholds.c): la recta del sensor de presión va al encabezado del archivo. */
tech_params_t g_tech = { 1, 70, 65, NIBP_CAL_ZERO_MV, NIBP_CAL_SPAN_MV, NIBP_CAL_SPAN_MMHG, NIBP_PERIOD_DAY_MIN };
float nvs_tech_mv_per_mmhg(void) { return (g_tech.cal_span_mv - g_tech.cal_zero_mv) / g_tech.cal_span_mmhg; }
void alarm_manager_raise(uint8_t c) { (void)c; }
void alarm_manager_clear(uint8_t c) { (void)c; }
void ble_gatt_request_slow_telemetry(void) {}
void watchdog_feed_checkpoint(watchdog_checkpoint_t cp) { (void)cp; }
void watchdog_checkpoint_grace(watchdog_checkpoint_t cp, uint32_t ms) { (void)cp; (void)ms; }
uint32_t rtc_time_now_unix(void) { return 1792216800U + (uint32_t)(stub_now_ms / 1000); }
bool rtc_time_programmed(void) { return true; }
float battery_monitor_min_pack_v(void) { return 7.0f; }
void saadc_stream_get_stats(saadc_stream_stats_t *o) { memset(o, 0, sizeof(*o)); }
void nibp_control_get_stats(nibp_cycle_stats_t *o) { memset(o, 0, sizeof(*o)); }

/* ---- registro de lo que el hilo SD informa ---- */
#define MAX_REC 256
static struct { uint8_t type; uint32_t lat_cyc; } rec[MAX_REC];
static unsigned n_rec;

void test_instr_sd_frame(uint8_t type, uint32_t lat_cyc)
{
	assert(n_rec < MAX_REC);
	rec[n_rec].type = type;
	rec[n_rec].lat_cyc = lat_cyc;
	n_rec++;
}

/* Ciclos esperados para `ms` de reloj simulado (el stub cuenta a 32 768 Hz y redondea hacia abajo). */
static bool lat_is_ms(uint32_t cyc, int64_t ms)
{
	const int64_t exp = (ms * STUB_CYC_PER_SEC) / 1000;

	return (int64_t)cyc >= exp - 1 && (int64_t)cyc <= exp + 1;
}

/* ---- el lazo del hilo, ejecutado a mano: avanza el reloj y DESPUÉS procesa (como un hilo atrasado) ---- */
static void pump(int64_t advance_ms)
{
	static cmd_item_t c;

	stub_now_ms += advance_ms;
	while (k_msgq_get(&cmd_q, &c, K_NO_WAIT) == 0) { handle_cmd(&c); }
	for (int i = 0; i < 20; i++) { process_queues(8U); }
	housekeeping(k_uptime_get());
}

static uint32_t ecg_idx, prs_idx;

static void put_ecg_block(void)
{
	uint16_t s[STORAGE_ECG_BLOCK_MAX];

	for (unsigned i = 0; i < STORAGE_ECG_BLOCK_MAX; i++) { s[i] = (uint16_t)((ecg_idx + i) & 0x3FFF); }
	assert(storage_put_ecg(rtc_time_now_unix(), ecg_idx, 0, s, STORAGE_ECG_BLOCK_MAX) == 0);
	ecg_idx += STORAGE_ECG_BLOCK_MAX;
}

static void put_prs_group(void)
{
	uint16_t dc[STORAGE_PRS_BLOCK_MAX], ac[STORAGE_PRS_BLOCK_MAX];

	for (unsigned i = 0; i < STORAGE_PRS_BLOCK_MAX; i++) { dc[i] = (uint16_t)(1000 + i); ac[i] = (uint16_t)(2000 + i); }
	assert(storage_put_pressure(rtc_time_now_unix(), prs_idx, dc, ac, STORAGE_PRS_BLOCK_MAX) == 0);
	prs_idx += STORAGE_PRS_BLOCK_MAX * SAADC_NIBP_DECIMATION;
}

int main(int argc, char **argv)
{
	(void)argv;
	stub_log_enabled = (argc > 1);
	if (system("rm -rf stub_sd_root; mkdir -p stub_sd_root") != 0) {
		return 1;
	}
	stub_now_ms = 100000;

	storage_sd_init();
	assert(storage_open(rtc_time_now_unix(), true, 80));
	pump(0);
	assert(sd_state == SD_RECORDING);

	/* 1) ECG al día: cada bloque se procesa 200 ms después de encolado. Una trama (5 bloques) -> UNA medición de
	 *    200 ms, tomada del 5º bloque (el que la completa), no del 1º (que tendría 1 s). */
	for (int b = 0; b < 5; b++) {
		put_ecg_block();
		pump(200);
	}
	assert(n_rec == 1 && rec[0].type == SDF_TYPE_ECG && lat_is_ms(rec[0].lat_cyc, 200));
	printf("- ECG al día: 1 trama, L_SD = %u ciclos (200 ms)\n", (unsigned)rec[0].lat_cyc);

	/* 2) Hilo SD atrasado 1,5 s (p. ej. un fs_sync lento): los 5 bloques esperan en la cola. L = 1500 ms desde el
	 *    5º bloque. */
	for (int b = 0; b < 5; b++) {
		put_ecg_block();
	}
	pump(1500);
	assert(n_rec == 2 && rec[1].type == SDF_TYPE_ECG && lat_is_ms(rec[1].lat_cyc, 1500));
	printf("- hilo atrasado: L_SD = %u ciclos (1500 ms)\n", (unsigned)rec[1].lat_cyc);

	/* 3) Trama de ECG PARCIAL (2 bloques y luego nada): sale por tiempo (SD_PARTIAL_FLUSH_MS) y NO se mide. */
	put_ecg_block();
	pump(200);
	put_ecg_block();
	pump(200);
	pump(SD_PARTIAL_FLUSH_MS + 500);
	assert(!ecg_open && n_rec == 2);
	printf("- trama parcial por tiempo: no se mide\n");

	/* 4) Hueco: el bloque siguiente cae en otra trama; la anterior sale incompleta y no se mide. Se rearma la
	 *    alineación saltando a la próxima trama. */
	ecg_idx = ((ecg_idx / SDF_ECG_PER_FRAME) + 2U) * SDF_ECG_PER_FRAME;
	put_ecg_block();
	pump(200);
	ecg_idx += 2U * SDF_ECG_PER_FRAME;   /* hueco de 2 tramas */
	for (int b = 0; b < 5; b++) {
		put_ecg_block();
		pump(200);
	}
	assert(n_rec == 3 && rec[2].type == SDF_TYPE_ECG && lat_is_ms(rec[2].lat_cyc, 200));
	printf("- hueco: solo se mide la trama completa\n");

	/* 5) Presión: 12 grupos llenan una trama (medida desde el 12º); 3 más y la marca de fin cierran la parcial
	 *    (medida desde la MARCA, que se procesa en el mismo instante: 0 ms). */
	for (int g = 0; g < 12; g++) {
		put_prs_group();
		pump(200);
	}
	assert(n_rec == 4 && rec[3].type == SDF_TYPE_PRESSURE && lat_is_ms(rec[3].lat_cyc, 200));
	for (int g = 0; g < 3; g++) {
		put_prs_group();
		pump(200);
	}
	assert(n_rec == 4);
	assert(storage_put_pressure_end() == 0);
	pump(0);
	assert(n_rec == 5 && rec[4].type == SDF_TYPE_PRESSURE && lat_is_ms(rec[4].lat_cyc, 0));
	printf("- presión: trama llena (200 ms) y parcial de fin de ciclo (0 ms)\n");

	/* 6) Presión cortada sin marca de fin: la parcial sale por tiempo y NO se mide. */
	prs_idx += 1000;
	put_prs_group();
	pump(200);
	pump(SD_PARTIAL_FLUSH_MS + 500);
	assert(prs_n == 0 && n_rec == 5);
	printf("- presión parcial por tiempo: no se mide\n");

	/* 6b) Grupos desalineados (un grupo parcial de 5): la trama se completa cuando el grupo siguiente ya no cabe
	 *     (115 + 10 > 120). Se mide desde ese grupo, que es el que la cierra. */
	prs_idx += 1000;
	{
		uint16_t dc[STORAGE_PRS_BLOCK_MAX] = {0}, ac[STORAGE_PRS_BLOCK_MAX] = {0};

		assert(storage_put_pressure(rtc_time_now_unix(), prs_idx, dc, ac, 5) == 0);
		prs_idx += 5 * SAADC_NIBP_DECIMATION;
		pump(200);
	}
	for (int g = 0; g < 11; g++) {
		put_prs_group();
		pump(200);
	}
	assert(n_rec == 5 && prs_n == 115);
	put_prs_group();
	pump(300);
	assert(n_rec == 6 && rec[5].type == SDF_TYPE_PRESSURE && lat_is_ms(rec[5].lat_cyc, 300));
	assert(storage_put_pressure_end() == 0);
	pump(0);
	assert(n_rec == 7 && lat_is_ms(rec[6].lat_cyc, 0));
	printf("- presión desalineada: trama cerrada por desborde medida (300 ms)\n");

	/* 7) Las tramas de eventos no se miden (se agrupan a propósito hasta 5 s). */
	{
		const int16_t v[3] = { 1, 2, 3 };

		assert(storage_put_event(SDF_EVT_TEST, SDF_TEST_SD, rtc_time_now_unix(), v, false) == 0);
		pump(0);                          /* entra a la trama pendiente */
		assert(evt_pend_n == 1);
		pump(SD_EVENT_GROUP_MS + 100);    /* y sale agrupada */
		assert(evt_pend_n == 0 && n_rec == 7);
	}
	printf("- eventos: no se miden\n");

	assert(storage_close(SD_STOP_NORMAL, 100) || true);
	pump(0);
	assert(sd_state == SD_IDLE);
	printf("sd_instr: OK\n");
	return 0;
}
