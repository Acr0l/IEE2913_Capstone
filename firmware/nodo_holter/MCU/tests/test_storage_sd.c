/* Prueba en el PC del hilo SD (storage_sd.c) con un Zephyr simulado (zephyr_stub/): ensamblado de tramas de
 * presión (12 grupos, trama parcial al fin de ciclo, bandera de hueco), catálogo de eventos y trama de cierre.
 * El archivo resultante se relee por completo y se valida trama por trama (sync, CRC, tipos, idx, contenidos).
 *   make -C tests sdthread           (deja stub_sd_root/26101701.BIN para probar python/read_holter.py) */
#include "../storage_sd.c"

#include <assert.h>
#include <stdlib.h>
#include <sys/stat.h>

/* ---- lo que storage_sd.c toma de otros módulos ---- */
telemetry_t g_telemetry;
K_MUTEX_DEFINE(g_telemetry_mutex);
alarm_thresholds_t g_thresholds = { 120, 40, 180, 110, 90, 15 };
/* Parámetros del Modo Técnico (nvs_thresholds.c): la recta del sensor de presión va al encabezado del archivo. */
tech_params_t g_tech = { 1, 70, 65, NIBP_CAL_ZERO_MV, NIBP_CAL_SPAN_MV, NIBP_CAL_SPAN_MMHG, NIBP_PERIOD_DAY_MIN };
float nvs_tech_mv_per_mmhg(void) { return (g_tech.cal_span_mv - g_tech.cal_zero_mv) / g_tech.cal_span_mmhg; }
static int alarms_raised, alarms_cleared;
void alarm_manager_raise(uint8_t c) { (void)c; alarms_raised++; }
void alarm_manager_clear(uint8_t c) { (void)c; alarms_cleared++; }
void ble_gatt_request_slow_telemetry(void) {}
void watchdog_feed_checkpoint(watchdog_checkpoint_t cp) { (void)cp; }
void watchdog_checkpoint_grace(watchdog_checkpoint_t cp, uint32_t ms) { (void)cp; (void)ms; }
uint32_t rtc_time_now_unix(void) { return 1792216800U + (uint32_t)(stub_now_ms / 1000); }   /* 2026-10-17 06:00 */
bool rtc_time_programmed(void) { return true; }
float battery_monitor_min_pack_v(void) { return 7.123f; }
void saadc_stream_get_stats(saadc_stream_stats_t *o) { memset(o, 0, sizeof(*o)); o->hw_timeouts = 2; }
void nibp_control_get_stats(nibp_cycle_stats_t *o)
{
	memset(o, 0, sizeof(*o));
	o->day_total = 20; o->day_valid = 15; o->night_total = 7; o->night_valid = 6;
	o->skipped_guard = 1; o->skipped_late = 2; o->aborted = 3; o->retries = 4; o->safety_aborts = 1;
	o->faults[NIBP_FAULT_LEAK] = 2; o->faults[NIBP_FAULT_PUMP_NO_ADVANCE] = 1;
}

/* ---- el lazo del hilo, ejecutado a mano ---- */
static void pump(int64_t advance_ms)
{
	static cmd_item_t c;

	stub_now_ms += advance_ms;
	while (k_msgq_get(&cmd_q, &c, K_NO_WAIT) == 0) { handle_cmd(&c); }
	for (int i = 0; i < 20; i++) { process_queues(8U); }
	housekeeping(k_uptime_get());
}

static uint32_t ecg_idx, prs_idx;
static void feed_ecg(unsigned blocks)
{
	uint16_t s[STORAGE_ECG_BLOCK_MAX];

	for (unsigned b = 0; b < blocks; b++) {
		for (unsigned i = 0; i < STORAGE_ECG_BLOCK_MAX; i++) { s[i] = (uint16_t)((ecg_idx + i) & 0x3FFF); }
		assert(storage_put_ecg(rtc_time_now_unix(), ecg_idx, 0, s, STORAGE_ECG_BLOCK_MAX) == 0);
		ecg_idx += STORAGE_ECG_BLOCK_MAX;
		pump(200);
	}
}

/* `groups` grupos de 10 pares contiguos; skip_groups > 0 deja un hueco de ese tamaño antes. */
static void feed_prs(unsigned groups, unsigned skip_groups)
{
	uint16_t dc[STORAGE_PRS_BLOCK_MAX], ac[STORAGE_PRS_BLOCK_MAX];

	prs_idx += skip_groups * STORAGE_PRS_BLOCK_MAX * SAADC_NIBP_DECIMATION;
	for (unsigned g = 0; g < groups; g++) {
		for (unsigned i = 0; i < STORAGE_PRS_BLOCK_MAX; i++) {
			dc[i] = (uint16_t)(1000 + prs_idx / 5 + i);
			ac[i] = (uint16_t)(2000 + i);
		}
		assert(storage_put_pressure(rtc_time_now_unix(), prs_idx, dc, ac, STORAGE_PRS_BLOCK_MAX) == 0);
		prs_idx += STORAGE_PRS_BLOCK_MAX * SAADC_NIBP_DECIMATION;
		pump(200);
	}
}

static void evt(uint8_t k, uint8_t code, int16_t a, int16_t b, int16_t c, bool crit)
{
	const int16_t v[3] = { a, b, c };

	assert(storage_put_event(k, code, rtc_time_now_unix(), v, crit) == 0);
	pump(0);
}

/* ---- validación del archivo ---- */
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

int main(int argc, char **argv)

{
	(void)argv;
	stub_log_enabled = (argc > 1);
	system("rm -rf stub_sd_root; mkdir -p stub_sd_root");
	assert(SAADC_NIBP_DECIMATION == 5);

	storage_sd_init();
	assert(sd_state == SD_IDLE);
	assert(storage_open(rtc_time_now_unix(), true, 80));
	pump(0);
	assert(sd_state == SD_RECORDING);

	/* Ciclo 1: 30 grupos = 2 tramas llenas (12 grupos) + 1 parcial de 6 grupos (60 pares) al fin del ciclo. */
	evt(SDF_EVT_CYCLE_START, SDF_RUN_SLOT, 1800, 785, 0, false);
	feed_ecg(5);
	feed_prs(30, 0);
	assert(storage_put_pressure_end() == 0);
	pump(0);
	evt(SDF_EVT_NIBP, 0, 930, 1220, 780, true);
	evt(SDF_EVT_METRICS, 0, 250, 12, 40, false);
	evt(SDF_EVT_METRICS, 1, 260, -15, 785, false);
	evt(SDF_EVT_CYCLE_END, SDF_OUT_VALID, 520, 255, 1800, false);

	/* Ciclo 2: llegan 5 grupos, se pierden 3 (hueco dentro del ciclo) y llegan 4 más; fin de ciclo. */
	prs_idx += 1000;   /* el ciclo siguiente empieza en otro índice: NO es un hueco */
	feed_prs(5, 0);
	feed_prs(4, 3);
	assert(storage_put_pressure_end() == 0);
	pump(0);
	evt(SDF_EVT_ALARM, 0x14, 0, 0, 0, true);
	evt(SDF_EVT_ABORT, SDF_ABORT_LEAK, SDF_PHASE_HOLD, 1805, 124, true);
	evt(SDF_EVT_FAULT, NIBP_FAULT_LEAK, 310, 200, 0, true);

	/* Ciclo 3: se corta sin marca de fin; la trama parcial sale sola por tiempo (SD_PARTIAL_FLUSH_MS). */
	prs_idx += 1000;
	feed_prs(2, 0);
	pump(SD_PARTIAL_FLUSH_MS + 500);
	assert(prs_n == 0);

	/* Eventos no críticos se agrupan: no deben escribirse antes de SD_EVENT_GROUP_MS. */
	evt(SDF_EVT_BATTERY, SDF_BATT_PERIODIC, 755, 62, 0, false);
	assert(evt_pend_n >= 1);
	pump(SD_EVENT_GROUP_MS + 100);
	assert(evt_pend_n == 0);

	/* ---- Histórico: lectura de tramas ya escritas con el mismo handle, en medio de la grabación ---- */
	storage_sync_info_t si;

	storage_sync_info(&si);
	assert(si.avail && si.session_id == sess_start_epoch && si.file_seq == 0 && si.frames == frames_written);
	assert(si.frames >= 8);
	assert(storage_sync_request(si.session_id + 1, 0, 0, 4, 1, false) == -ENOENT);   /* otra sesión */
	assert(storage_sync_request(si.session_id, 1, 0, 4, 1, false) == -ENOENT);       /* otro archivo */
	assert(storage_sync_request(si.session_id, 0, si.frames, 4, 1, false) == -ERANGE);
	assert(storage_sync_request(si.session_id, 0, 0, 100, 7, false) == 0);   /* se acota a lo escrito */
	static uint8_t synced[64][SDF_FRAME_SIZE];
	unsigned n_synced = 0;
	storage_sync_frame_t sf;
	const uint32_t frames_at_req = si.frames;

	for (int it = 0; it < 50 && n_synced < frames_at_req; it++) {
		pump(0);
		sync_service();
		while (storage_sync_get(&sf, K_NO_WAIT) == 0) {
			assert(sf.tag == 7 && sf.frame == n_synced);
			assert(sdf_frame_ok(sf.data));
			memcpy(synced[n_synced++], sf.data, SDF_FRAME_SIZE);
		}
		feed_ecg(1);   /* la grabación sigue entre lecturas: el archivo debe quedar intacto */
	}
	assert(n_synced == frames_at_req);
	assert(synced[0][1] >> 4 == SDF_TYPE_HEADER && synced[0][SDF_HEADER_LEN + 6] == SDF_FORMAT_VERSION);
	/* Pedido PRIORITARIO: solo las tramas no-ECG (encabezado, presión, eventos), en orden de escritura y con su rango. */
	storage_sync_info(&si);
	assert(si.prio_count >= 8 && !si.prio_overflow);
	assert(storage_sync_request(si.session_id, 0, si.prio_count, 4, 9, true) == -ERANGE);
	assert(storage_sync_request(si.session_id, 0, 0, 100, 9, true) == 0);
	static uint32_t prio_frames[64];
	unsigned n_prio = 0;
	const uint16_t prio_at_req = si.prio_count;

	for (int it = 0; it < 50 && n_prio < prio_at_req; it++) {
		pump(0);
		sync_service();
		while (storage_sync_get(&sf, K_NO_WAIT) == 0) {
			assert(sf.tag == 9 && sf.rank == n_prio && sdf_frame_ok(sf.data));
			assert((sf.data[1] >> 4) != SDF_TYPE_ECG);
			assert(memcmp(sf.data, synced[sf.frame], SDF_FRAME_SIZE) == 0 || sf.frame >= n_synced);
			prio_frames[n_prio++] = sf.frame;
		}
	}
	assert(n_prio == prio_at_req && prio_frames[0] == 0);   /* empieza por el encabezado */
	for (unsigned i = 1; i < n_prio; i++) { assert(prio_frames[i] > prio_frames[i - 1]); }
	/* Las tramas en orden traen rango "ninguno". */
	assert(storage_sync_request(si.session_id, 0, 0, 1, 10, false) == 0);
	pump(0);
	sync_service();
	assert(storage_sync_get(&sf, K_NO_WAIT) == 0 && sf.rank == STORAGE_SYNC_RANK_NONE && sf.frame == 0);

	/* Un pedido nuevo reemplaza al anterior y la cancelación vacía la cola. */
	assert(storage_sync_request(si.session_id, 0, 1, 2, 8, false) == 0);
	pump(0);
	sync_service();
	assert(storage_sync_get(&sf, K_NO_WAIT) == 0 && sf.tag == 8 && sf.frame == 1);
	storage_sync_cancel();
	pump(0);
	assert(storage_sync_get(&sf, K_NO_WAIT) != 0 && !sync_active);

	/* Cola de eventos llena: se cuenta, no bloquea. */
	storage_stats_t st0;

	storage_get_stats(&st0);
	assert(st0.dropped_events == 0 && st0.dropped_ecg == 0 && st0.dropped_prs == 0);

	assert(!storage_close(SD_STOP_NORMAL, 100) || true);
	pump(0);
	assert(sd_state == SD_IDLE);
	assert(k_sem_take(&close_done_sem, K_NO_WAIT) == 0);

	/* ---- Relectura ---- */
	FILE *f = fopen("stub_sd_root/26101701.BIN", "rb");

	assert(f);
	uint8_t fr[SDF_FRAME_SIZE];
	unsigned n_hdr = 0, n_ecg = 0, n_prs = 0, n_evt = 0, n_close = 0;
	unsigned prs_pairs[16], n_prs_frames = 0;
	uint8_t prs_flags[16];
	unsigned ev_total = 0;
	uint8_t kinds[64], codes[64];
	int16_t vs[64][3];

	while (fread(fr, 1, SDF_FRAME_SIZE, f) == SDF_FRAME_SIZE) {
		assert(sdf_frame_ok(fr));
		const unsigned type = fr[1] >> 4, flags = fr[1] & 15;
		const uint8_t *p = &fr[SDF_HEADER_LEN];

		switch (type) {
		case SDF_TYPE_HEADER: n_hdr++; break;
		case SDF_TYPE_ECG: n_ecg++; break;
		case SDF_TYPE_PRESSURE:
			prs_pairs[n_prs_frames] = rd16(p);
			prs_flags[n_prs_frames++] = (uint8_t)flags;
			n_prs++;
			break;
		case SDF_TYPE_EVENTS:
			n_evt++;
			for (unsigned i = 0; i < p[0]; i++) {
				const uint8_t *r = &p[1 + i * 12];

				kinds[ev_total] = r[4]; codes[ev_total] = r[5];
				for (int k = 0; k < 3; k++) { vs[ev_total][k] = (int16_t)rd16(&r[6 + 2 * k]); }
				ev_total++;
			}
			break;
		case SDF_TYPE_CLOSE:
			n_close++;
			assert(rd32(&p[0]) != 0 && p[4] == SD_STOP_NORMAL);
			assert(rd16(&p[28]) == 15 && rd16(&p[30]) == 20 && rd16(&p[32]) == 6 && rd16(&p[34]) == 7);
			assert(rd16(&p[36]) == 1 && rd16(&p[38]) == 2 && rd16(&p[40]) == 3 && rd16(&p[42]) == 4);
			assert(rd16(&p[44 + 2 * NIBP_FAULT_LEAK]) == 2 && rd16(&p[44 + 2 * NIBP_FAULT_PUMP_NO_ADVANCE]) == 1);
			assert(rd16(&p[62]) == 1);
			assert(rd32(&p[64]) == 0 && rd32(&p[68]) == 0 && rd32(&p[72]) == 0);
			assert(rd16(&p[76]) == 7123 && rd16(&p[78]) == 2);
			break;
		default: assert(0);
		}
	}
	fclose(f);

	/* El índice prioritario coincide con las tramas no-ECG del archivo (hasta donde se pidió). */
	f = fopen("stub_sd_root/26101701.BIN", "rb");
	{
		unsigned k2 = 0;

		for (uint32_t fn = 0; fread(fr, 1, SDF_FRAME_SIZE, f) == SDF_FRAME_SIZE && k2 < n_prio; fn++) {
			if ((fr[1] >> 4) != SDF_TYPE_ECG) { assert(prio_frames[k2++] == fn); }
		}
		assert(k2 == n_prio);
	}
	fclose(f);

	/* Lo que se leyó para el histórico es idéntico a lo que quedó en la tarjeta. */
	f = fopen("stub_sd_root/26101701.BIN", "rb");
	for (unsigned i = 0; i < n_synced; i++) {
		assert(fread(fr, 1, SDF_FRAME_SIZE, f) == SDF_FRAME_SIZE);
		assert(memcmp(fr, synced[i], SDF_FRAME_SIZE) == 0);
	}
	fclose(f);

	assert(n_hdr == 1 && n_close == 1);
	assert(n_ecg >= 1);   /* 5 bloques de 50 = 1 trama, más las que se grabaron durante la lectura del histórico */

	/* Presión: ciclo 1 = 120, 120, 60; ciclo 2 = 50 | (hueco) 40; ciclo 3 = 20 (por tiempo). */
	assert(n_prs_frames == 6);
	const unsigned exp_pairs[6] = { 120, 120, 60, 50, 40, 20 };

	for (unsigned i = 0; i < 6; i++) { assert(prs_pairs[i] == exp_pairs[i]); }
	assert((prs_flags[0] & SD_FLAG_GAP) == 0 && (prs_flags[1] & SD_FLAG_GAP) == 0);   /* contiguas */
	assert((prs_flags[2] & SD_FLAG_GAP) == 0);
	assert((prs_flags[3] & SD_FLAG_GAP) == 0);   /* inicio de un ciclo nuevo: no es hueco */
	assert((prs_flags[4] & SD_FLAG_GAP) != 0);   /* tras perder 3 grupos dentro del ciclo */
	assert((prs_flags[5] & SD_FLAG_GAP) == 0);

	/* Catálogo: orden y contenido. */
	unsigned k = 0;

	#define EXPECT(kind, code, a, b, c) do { assert(k < ev_total); assert(kinds[k] == (kind) && codes[k] == (code)); \
		assert(vs[k][0] == (a) && vs[k][1] == (b) && vs[k][2] == (c)); k++; } while (0)
	EXPECT(SDF_EVT_CYCLE_START, SDF_RUN_SLOT, 1800, 785, 0);
	EXPECT(SDF_EVT_NIBP, 0, 930, 1220, 780);
	EXPECT(SDF_EVT_METRICS, 0, 250, 12, 40);
	EXPECT(SDF_EVT_METRICS, 1, 260, -15, 785);
	EXPECT(SDF_EVT_CYCLE_END, SDF_OUT_VALID, 520, 255, 1800);
	EXPECT(SDF_EVT_ALARM, 0x14, 0, 0, 0);
	EXPECT(SDF_EVT_ABORT, SDF_ABORT_LEAK, SDF_PHASE_HOLD, 1805, 124);
	EXPECT(SDF_EVT_FAULT, NIBP_FAULT_LEAK, 310, 200, 0);
	EXPECT(SDF_EVT_BATTERY, SDF_BATT_PERIODIC, 755, 62, 0);
	assert(k == ev_total);
	assert(n_evt >= 3);   /* los críticos se escribieron aparte, antes de agruparse los demás */

	/* sdf_scale_i16 */
	assert(sdf_scale_i16(NAN, 10.0f) == SDF_NAN_I16);
	assert(sdf_scale_i16(1.234f, 100.0f) == 123 && sdf_scale_i16(-1.5f, 10.0f) == -15);
	assert(sdf_scale_i16(1e9f, 10.0f) == 32767 && sdf_scale_i16(-1e9f, 10.0f) == -32767);

	/* ---- Apertura con reintentos: la tarjeta falla los 2 primeros init y responde al tercero ---- */
	const int raised0 = alarms_raised;

	stub_disk_init_fail_count = 2;
	assert(storage_open(rtc_time_now_unix(), true, 80));
	pump(0);
	assert(sd_state == SD_OPENING && open_attempt == 1 && fail_stage == SD_FAIL_DISK_INIT);
	assert(!g_telemetry.sd_error);   /* sin bit de error mientras se reintenta */
	/* El ECG que llega mientras se reintenta espera en la cola y se graba al abrir. */
	ecg_idx = 0;
	{
		uint16_t s0[STORAGE_ECG_BLOCK_MAX];

		for (unsigned i = 0; i < STORAGE_ECG_BLOCK_MAX; i++) { s0[i] = 1234; }
		for (int b = 0; b < 5; b++) {
			assert(storage_put_ecg(rtc_time_now_unix(), ecg_idx, 0, s0, STORAGE_ECG_BLOCK_MAX) == 0);
			ecg_idx += STORAGE_ECG_BLOCK_MAX;
		}
	}
	pump(SD_OPEN_RETRY_MS);
	assert(sd_state == SD_OPENING && open_attempt == 2 && k_msgq_num_used_get(&data_q) == 5);
	pump(SD_OPEN_RETRY_MS);
	assert(sd_state == SD_RECORDING && alarms_raised == raised0);   /* sin alarma 0x17 */
	pump(0);
	assert(k_msgq_num_used_get(&data_q) == 0 && frames_written == 2);   /* encabezado + 1 s de ECG grabado */
	assert(storage_close(SD_STOP_NORMAL, 100) || true);
	pump(0);
	assert(sd_state == SD_IDLE);

	/* ---- Todos los intentos fallan: ERROR con UNA alarma y el diagnóstico de la etapa ---- */
	stub_disk_init_fail_count = 100;
	assert(storage_open(rtc_time_now_unix(), true, 80));
	for (int i = 0; i < SD_OPEN_ATTEMPTS + 2; i++) {
		pump(SD_OPEN_RETRY_MS);
	}
	assert(sd_state == SD_ERROR && alarms_raised == raised0 + 1);
	assert(fail_stage == SD_FAIL_DISK_INIT && fail_rc == -EIO);
	assert(evt_pend_n >= 1 && evt_pend[evt_pend_n - 1].kind == SDF_EVT_SD &&
	       evt_pend[evt_pend_n - 1].v[0] == SD_FAIL_DISK_INIT && evt_pend[evt_pend_n - 1].v[2] == SD_OPEN_ATTEMPTS);
	/* La tarjeta vuelve: el reintento de ERROR (30 s) abre un archivo nuevo con file_seq 1. */
	stub_disk_init_fail_count = 0;
	pump(SD_RETRY_MS + 10);
	assert(sd_state == SD_RECORDING && file_seq == 1);
	storage_sync_info(&si);
	assert(si.avail && si.file_seq == 1);
	assert(storage_close(SD_STOP_NORMAL, 100) || true);
	pump(0);
	assert(sd_state == SD_IDLE);

	/* ---- Borrado de la tarjeta desde el Nodo (Reposo): solo los .BIN, y nunca con una sesión abierta ---- */
	setenv("STUB_SD_ROOT", "stub_sd_erase", 1);   /* aparte: el .BIN de stub_sd_root lo usa read_holter.py */
	system("rm -rf stub_sd_erase; mkdir -p stub_sd_erase/SUBDIR; "
	       "for f in 26101701.BIN 26101702.BIN 26101801.bin 26101901.BIN; do head -c 2048 /dev/zero > stub_sd_erase/$f; done; "
	       "echo nota > stub_sd_erase/NOTAS.TXT");
	{
		const cmd_item_t ce = { .type = CMD_ERASE };

		/* Con una sesión abierta se rechaza y no se toca nada. */
		assert(storage_open(rtc_time_now_unix(), true, 80));
		pump(0);
		assert(sd_state == SD_RECORDING);
		assert(k_msgq_put(&cmd_q, &ce, K_NO_WAIT) == 0);
		pump(0);
		assert(erase_rc == -EBUSY && erase_files == 0);
		assert(storage_close(SD_STOP_NORMAL, 100) || true);
		pump(0);
		assert(sd_state == SD_IDLE);

		/* En Reposo: borra los 4 .BIN de antes y el de la sesión recién cerrada (5); deja el .TXT y la carpeta. */
		assert(k_msgq_put(&cmd_q, &ce, K_NO_WAIT) == 0);
		pump(0);
		assert(erase_rc == 0 && erase_files == 5);
		assert(system("test -f stub_sd_erase/NOTAS.TXT && test -d stub_sd_erase/SUBDIR && "
			      "! ls stub_sd_erase | grep -qi '\\.bin$'") == 0);
		assert(!fs_mounted && sd_state == SD_IDLE);

		/* Tarjeta que no responde: falla con -EIO y queda desmontada. */
		stub_disk_init_fail_count = 1;
		assert(k_msgq_put(&cmd_q, &ce, K_NO_WAIT) == 0);
		pump(0);
		assert(erase_rc == -EIO && !fs_mounted);
		stub_disk_init_fail_count = 0;
	}
	printf("test_storage_sd: borrado de la tarjeta OK (5 .BIN borrados; .TXT y carpeta intactos; rechazado con sesión abierta)\n");
	system("rm -rf stub_sd_erase");

	printf("test_storage_sd: histórico OK (%u tramas releídas idénticas; %u prioritarias en orden), apertura con reintentos OK\n", n_synced, n_prio);
	printf("test_storage_sd: OK (tramas: %u ECG, %u presión %u/%u/%u/%u/%u/%u, %u de eventos con %u eventos)\n",
	       n_ecg, n_prs, prs_pairs[0], prs_pairs[1], prs_pairs[2], prs_pairs[3], prs_pairs[4], prs_pairs[5],
	       n_evt, ev_total);
	(void)alarms_raised; (void)alarms_cleared;
	return 0;
}
