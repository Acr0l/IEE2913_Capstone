/* ============================================================================
 *  test_banco_proto.c — Protocolo del firmware de banco (banco/banco_codec.c REAL, C puro).
 *
 *    make -C tests banco
 *
 *  1) Comprueba el escritor, los bloques de estado, las respuestas, el log y la tabla de parámetros.
 *  2) Escribe el VECTOR COMÚN banco_vector.json (en Nodo/test/fixtures/ si la carpeta del Nodo está al lado): cada
 *     mensaje en hexadecimal junto con los valores con que se armó. La prueba del navegador
 *     (Nodo/test/test_banco_proto.js) decodifica esos bytes con data_banco/banco_proto.js y exige los mismos
 *     valores: si alguien cambia el formato en un lado y no en el otro, una de las dos pruebas falla.
 * ============================================================================ */

#include "banco_codec.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;

#define CHECK(c)                                                                \
	do {                                                                    \
		if (!(c)) {                                                     \
			printf("FALLA %s:%d: %s\n", __FILE__, __LINE__, #c);    \
			fails++;                                                \
		}                                                               \
	} while (0)

/* ---- JSON del vector ---------------------------------------------------------------------------------------- */
static FILE *vec;
static int nvec;

static void vec_hex(const char *name, const uint8_t *b, size_t n)
{
	fprintf(vec, "%s\n    {\"name\": \"%s\", \"hex\": \"", nvec++ ? "}," : "", name);
	for (size_t i = 0; i < n; i++) {
		fprintf(vec, "%02x", b[i]);
	}
	fprintf(vec, "\", \"expect\": ");
}

/* ---- Pruebas ---------------------------------------------------------------------------------------------- */
static void test_writer(void)
{
	uint8_t buf[6];
	banco_wr_t w;

	banco_wr_init(&w, buf, sizeof(buf));
	banco_put_u32(&w, 0x04030201U);
	banco_put_u16(&w, 0x0605U);
	CHECK(!w.ovf && w.n == 6U);
	CHECK(buf[0] == 1 && buf[3] == 4 && buf[4] == 5 && buf[5] == 6);
	banco_put_u8(&w, 7);   /* no cabe */
	CHECK(w.ovf && w.n == 6U);

	CHECK(banco_get_u16((const uint8_t *)"\x34\x12") == 0x1234U);
	CHECK(banco_get_u32((const uint8_t *)"\x78\x56\x34\x12") == 0x12345678U);
	uint8_t f[4];

	banco_wr_init(&w, f, sizeof(f));
	banco_put_f32(&w, -1.5f);
	CHECK(banco_get_f32(f) == -1.5f);
}

static void test_status(void)
{
	uint8_t buf[BANCO_NOTIFY_MAX];
	banco_wr_t w;

	const banco_sys_t sys = {
		.estado = BANCO_EST_ENCENDIDA, .ind = BANCO_IND_SYS_SIN_KEEPALIVE, .uptime_s = 3725U,
		.reset_cause = 0x11U, .politica = BANCO_POLITICA_APAGAR, .ka_edad_ms = 450U, .perdidas = 3U,
		.ult_tipo = BANCO_PERDIDA_KEEPALIVE, .ult_t_s = 3600U, .ult_accion = BANCO_POLITICA_APAGAR,
		.conectado = 1U, .log_perdidas = 2U,
	};
	const banco_alim_t alim = { .estado = BANCO_EST_ENCENDIDA, .ind = 0U, .vcc = 1U, .div = 0U, .riel = 1U,
				    .vcc_s = 125U, .riel_s = 7U };
	const banco_act_t act = {
		.estado = BANCO_EST_ENCENDIDA, .ind = BANCO_IND_ACT_VACIANDO, .bomba_x10 = 655U, .sello_x10 = 1000U,
		.duty_valv_x10 = 0U, .logica = 1U, .pol_bomba = 0U, .pol_valv = 1U, .hz_bomba = 20000.0f,
		.hz_valv = 10.0f, .vaciado_ms = 4200U,
	};
	const banco_io_t io = { .estado = BANCO_EST_APAGADA, .ind = 0U, .sw1 = 0U, .sw2 = 1U, .pulsos_sw1 = 12U,
				.pulsos_sw2 = 65535U };
	const banco_ui_t ui = { .estado = BANCO_EST_ENCENDIDA, .ind = BANCO_IND_UI_PWM_ERR, .led = 1U, .buzzer_hz = 2400U,
				.buzzer_ms = 0xFFFFU };
	const banco_sen_t sen = { .estado = BANCO_EST_ENCENDIDA, .ind = BANCO_IND_SEN_LEADOFF | BANCO_IND_SEN_SAT,
				  .corriendo = 1U, .fs = 250U, .mask = BANCO_SEN_MASK_ALL, .lo_mas = 1U, .lo_menos = 0U,
				  .perdidos = 7U, .ecg_mv = 1650U, .pdc_mv = 1024U, .pac_mv = 1650U, .mmhg_x10 = -123 };
	const banco_ecg_t ecg = { .estado = BANCO_EST_OK, .ind = 0U, .activo = 1U, .fc_lpm = 72U, .latidos = 70000U,
				  .rr_ms = 833U, .rechazos = 3U, .snr_x10 = 152U, .amp_uv = 715000U,
				  .flags = BANCO_ECG_F_SALTO };
	const banco_i2c_t i2c = { .estado = BANCO_EST_ENCENDIDA, .ind = BANCO_IND_I2C_OSF, .bus = 1U,
				  .encontrados = BANCO_I2C_OLED | BANCO_I2C_RTC | BANCO_I2C_IMU, .oled = 1U, .imu_dir = 0x6A };
	const banco_sd_t sd = { .estado = BANCO_EST_FALLA, .ind = 0U, .ocupada = 0U, .ult_op = BANCO_OP_SD_TEST,
				.ult_etapa = BANCO_SD_ET_MONTAJE, .ult_errno = -5, .ult_ms = 123456U };

	banco_wr_init(&w, buf, sizeof(buf));
	banco_status_begin(&w, 123456789U);
	banco_enc_sys(&w, &sys);
	banco_enc_alim(&w, &alim);
	banco_enc_act(&w, &act);
	banco_enc_io(&w, &io);
	banco_enc_ui(&w, &ui);
	banco_enc_sen(&w, &sen);
	banco_enc_ecg(&w, &ecg);
	banco_enc_i2c(&w, &i2c);
	banco_enc_sd(&w, &sd);
	CHECK(!w.ovf);
	CHECK(w.n == BANCO_STATUS_HDR + 9U * BANCO_BLK_HDR + BANCO_SYS_LEN + BANCO_ALIM_LEN + BANCO_ACT_LEN +
		     BANCO_IO_LEN + BANCO_UI_LEN + BANCO_SEN_LEN + BANCO_ECG_LEN + BANCO_I2C_LEN + BANCO_SD_LEN);
	CHECK(buf[0] == BANCO_PROTO_VERSION);
	/* Primer bloque: SYS, len = 3 + datos */
	CHECK(buf[5] == BANCO_ETAPA_SYS && buf[6] == 3U + BANCO_SYS_LEN);
	CHECK(w.n <= BANCO_NOTIFY_MAX);

	vec_hex("status", buf, w.n);
	fprintf(vec, "{\"ver\": %d, \"t_ms\": 123456789, "
		"\"sys\": {\"estado\": %u, \"ind\": %u, \"uptime_s\": 3725, \"reset_cause\": 17, \"politica\": 2, "
		"\"ka_edad_ms\": 450, \"perdidas\": 3, \"ult_tipo\": 2, \"ult_t_s\": 3600, \"ult_accion\": 2, "
		"\"conectado\": 1, \"log_perdidas\": 2}, "
		"\"alim\": {\"estado\": 1, \"ind\": 0, \"vcc\": 1, \"div\": 0, \"riel\": 1, \"vcc_s\": 125, \"riel_s\": 7}, "
		"\"act\": {\"estado\": 1, \"ind\": %u, \"bomba_x10\": 655, \"sello_x10\": 1000, \"duty_valv_x10\": 0, "
		"\"logica\": 1, \"pol_bomba\": 0, \"pol_valv\": 1, \"hz_bomba\": 20000, \"hz_valv\": 10, \"vaciado_ms\": 4200}, "
		"\"io\": {\"estado\": 0, \"ind\": 0, \"sw1\": 0, \"sw2\": 1, \"pulsos_sw1\": 12, \"pulsos_sw2\": 65535}, "
		"\"ui\": {\"estado\": 1, \"ind\": %u, \"led\": 1, \"buzzer_hz\": 2400, \"buzzer_ms\": 65535}, "
		"\"sen\": {\"estado\": 1, \"ind\": %u, \"corriendo\": 1, \"fs\": 250, \"mask\": %u, \"lo_mas\": 1, "
		"\"lo_menos\": 0, \"perdidos\": 7, \"ecg_mv\": 1650, \"pdc_mv\": 1024, \"pac_mv\": 1650, \"mmhg_x10\": -123}, "
		"\"ecg\": {\"estado\": 3, \"ind\": 0, \"activo\": 1, \"fc_lpm\": 72, \"latidos\": 70000, \"rr_ms\": 833, "
		"\"rechazos\": 3, \"snr_x10\": 152, \"amp_uv\": 715000, \"flags\": 16}, "
		"\"i2c\": {\"estado\": 1, \"ind\": %u, \"bus\": 1, \"encontrados\": %u, \"oled\": 1, \"imu_dir\": 106}, "
		"\"sd\": {\"estado\": %u, \"ind\": 0, \"ocupada\": 0, \"ult_op\": %u, \"ult_etapa\": %u, "
		"\"ult_errno\": -5, \"ult_ms\": 123456}}",
		BANCO_PROTO_VERSION, BANCO_EST_ENCENDIDA, BANCO_IND_SYS_SIN_KEEPALIVE, BANCO_IND_ACT_VACIANDO,
		BANCO_IND_UI_PWM_ERR, BANCO_IND_SEN_LEADOFF | BANCO_IND_SEN_SAT, BANCO_SEN_MASK_ALL, BANCO_IND_I2C_OSF,
		BANCO_I2C_OLED | BANCO_I2C_RTC | BANCO_I2C_IMU, BANCO_EST_FALLA, BANCO_OP_SD_TEST, BANCO_SD_ET_MONTAJE);
}

static void test_resp(void)
{
	uint8_t buf[BANCO_NOTIFY_MAX];
	banco_wr_t w;

	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 42U, BANCO_OP_PARAM_SET, BANCO_RC_OK, 0);
	banco_put_u16(&w, BANCO_P_BOMBA_HZ);
	banco_put_f32(&w, 250.5f);
	CHECK(!w.ovf && w.n == BANCO_RESP_HDR + 6U);
	vec_hex("resp_param_set", buf, w.n);
	fprintf(vec, "{\"seq\": 42, \"op\": %d, \"rc\": 0, \"errno\": 0, \"id\": %d, \"valor\": 250.5}",
		BANCO_OP_PARAM_SET, BANCO_P_BOMBA_HZ);

	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 7U, 0x5AU, BANCO_RC_OP, -134);
	CHECK(w.n == BANCO_RESP_HDR && buf[2] == 0xFEU);
	vec_hex("resp_error", buf, w.n);
	fprintf(vec, "{\"seq\": 7, \"op\": 90, \"rc\": %d, \"errno\": -134}", BANCO_RC_OP);
}

static void test_log(void)
{
	uint8_t buf[BANCO_NOTIFY_MAX];
	banco_wr_t w;
	const char *txt = "banco_act: Válvula NC abierta";

	banco_wr_init(&w, buf, sizeof(buf));
	banco_log_encode(&w, BANCO_LOG_WRN, 987654U, txt, strlen(txt));
	CHECK(!w.ovf && w.n == BANCO_LOG_HDR + strlen(txt));
	vec_hex("log", buf, w.n);
	fprintf(vec, "{\"nivel\": %d, \"t_ms\": 987654, \"texto\": \"%s\"}", BANCO_LOG_WRN, txt);

	/* Corte en BANCO_LOG_TXT_MAX sin partir un carácter UTF-8 de 2 bytes que cae justo en el borde. */
	char big[BANCO_LOG_TXT_MAX + 10];

	memset(big, 'a', sizeof(big));
	big[BANCO_LOG_TXT_MAX - 1] = (char)0xC3;   /* "á" = C3 A1: el primer byte queda dentro, el segundo fuera */
	big[BANCO_LOG_TXT_MAX] = (char)0xA1;
	banco_wr_init(&w, buf, sizeof(buf));
	banco_log_encode(&w, BANCO_LOG_INF, 0U, big, sizeof(big));
	CHECK(!w.ovf && w.n == BANCO_LOG_HDR + BANCO_LOG_TXT_MAX - 1U);
	CHECK(BANCO_LOG_HDR + BANCO_LOG_TXT_MAX <= BANCO_NOTIFY_MAX);
}

static void test_params(void)
{
	/* Ids únicos, valor por defecto dentro del rango, opciones de los enumerados completas. */
	for (uint16_t i = 0; i < banco_param_count; i++) {
		const banco_param_def_t *d = &banco_param_defs[i];

		CHECK(d->min <= d->def && d->def <= d->max);
		CHECK(banco_param_index(d->id) == (int)i);
		for (uint16_t j = i + 1U; j < banco_param_count; j++) {
			CHECK(banco_param_defs[j].id != d->id);
		}
		if (d->tipo == BANCO_PTYPE_ENUM) {
			int n = 1;

			for (const char *p = d->opciones; *p; p++) {
				n += (*p == '|');
			}
			CHECK(n == (int)(d->max - d->min) + 1);
		}
		uint8_t buf[BANCO_NOTIFY_MAX];
		banco_wr_t w;

		banco_wr_init(&w, buf, sizeof(buf));
		banco_resp_begin(&w, 1U, BANCO_OP_PARAM_INFO, BANCO_RC_OK, 0);
		CHECK(banco_param_info_encode(&w, i));   /* cabe en una notificación */
	}
	CHECK(banco_param_count == BANCO_PARAM_N);
	CHECK(banco_param_index(9999U) == -1);

	/* Normalización: redondeo de INT/ENUM y límites físicos; NaN se rechaza. */
	const banco_param_def_t *ka = &banco_param_defs[banco_param_index(BANCO_P_KA_PLAZO_MS)];
	const banco_param_def_t *hz = &banco_param_defs[banco_param_index(BANCO_P_BOMBA_HZ)];
	float v;

	CHECK(banco_param_normalize(ka, 2999.6f, &v) && v == 3000.0f);
	CHECK(banco_param_normalize(ka, 10.0f, &v) && v == ka->min);
	CHECK(banco_param_normalize(hz, 1234.5f, &v) && v == 1234.5f);
	CHECK(banco_param_normalize(hz, 1.0e9f, &v) && v == hz->max);
	CHECK(!banco_param_normalize(hz, NAN, &v));
	uint8_t small[8];
	banco_wr_t ws;

	banco_wr_init(&ws, small, sizeof(small));
	CHECK(!banco_param_info_encode(&ws, banco_param_count));   /* posición fuera de la tabla */

	/* Vector: la válvula (enumerado con tildes y '|'). */
	uint8_t buf[BANCO_NOTIFY_MAX];
	banco_wr_t w;
	const int iv = banco_param_index(BANCO_P_VALV_LOGICA);
	const banco_param_def_t *d = &banco_param_defs[iv];

	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 9U, BANCO_OP_PARAM_INFO, BANCO_RC_OK, 0);
	CHECK(banco_param_info_encode(&w, (uint16_t)iv));
	vec_hex("resp_param_info", buf, w.n);
	fprintf(vec, "{\"seq\": 9, \"op\": %d, \"rc\": 0, \"idx\": %d, \"id\": %d, \"tipo\": %d, \"grupo\": %d, "
		"\"def\": %g, \"min\": %g, \"max\": %g, \"nombre\": \"%s\", \"unidad\": \"%s\", \"opciones\": \"%s\"}",
		BANCO_OP_PARAM_INFO, iv, d->id, d->tipo, d->grupo, (double)d->def, (double)d->min, (double)d->max,
		d->nombre, d->unidad, d->opciones);
}

/* Orden tal como la arma el navegador: [seq][op][args]. */
static void test_cmd_vector(void)
{
	uint8_t buf[BANCO_CMD_MAX];
	banco_wr_t w;

	banco_wr_init(&w, buf, sizeof(buf));
	banco_put_u8(&w, 200U);
	banco_put_u8(&w, BANCO_OP_VALVE);
	banco_put_u8(&w, 0U);
	banco_put_u16(&w, 735U);
	vec_hex("cmd_valve", buf, w.n);
	fprintf(vec, "{\"seq\": 200, \"op\": %d, \"modo\": 0, \"x10\": 735}", BANCO_OP_VALVE);

	banco_wr_init(&w, buf, sizeof(buf));
	banco_put_u8(&w, 3U);
	banco_put_u8(&w, BANCO_OP_PARAM_SET);
	banco_put_u16(&w, BANCO_P_POLITICA_ENLACE);
	banco_put_f32(&w, 1.0f);
	vec_hex("cmd_param_set", buf, w.n);
	fprintf(vec, "{\"seq\": 3, \"op\": %d, \"id\": %d, \"valor\": 1}", BANCO_OP_PARAM_SET, BANCO_P_POLITICA_ENLACE);
}

/* Mensajes de las fases 2 a 4: señales, RTC, batería, SD y las órdenes nuevas. */
static void test_fases(void)
{
	uint8_t buf[BANCO_NOTIFY_MAX];
	banco_wr_t w;

	/* Señales: 3 canales a 250 Hz -> 25 muestras por mensaje, 161 B. */
	CHECK(banco_sen_nch(BANCO_SEN_HW_MASK) == 3U && banco_sen_nch(BANCO_SEN_PDC) == 1U);
	CHECK(banco_sen_per_msg(250U, BANCO_SEN_HW_MASK) == 25U);
	CHECK(banco_sen_per_msg(500U, BANCO_SEN_HW_MASK) == (BANCO_NOTIFY_MAX - BANCO_STREAM_HDR) / 6U);
	CHECK(banco_sen_per_msg(50U, BANCO_SEN_ECG) == 5U);
	CHECK(banco_sen_per_msg(250U, 0U) == 0U);
	for (unsigned fs = BANCO_SEN_FS_MIN; fs <= BANCO_SEN_FS_MAX; fs += 50U) {
		for (uint8_t m = 1U; m <= BANCO_SEN_MASK_ALL; m++) {
			const unsigned n = banco_sen_per_msg((uint16_t)fs, m);

			CHECK(n >= 1U && BANCO_STREAM_HDR + 2U * n * banco_sen_nch(m) <= BANCO_NOTIFY_MAX);
		}
	}
	banco_wr_init(&w, buf, sizeof(buf));
	banco_stream_begin(&w, 65534U, 3000000001U, 250U, BANCO_SEN_ECG | BANCO_SEN_PAC, 3U);
	const uint16_t smp[6] = { 0U, 16383U, 8192U, 1U, 1234U, 4321U };

	for (int i = 0; i < 6; i++) {
		banco_put_u16(&w, smp[i]);
	}
	CHECK(!w.ovf && w.n == BANCO_STREAM_HDR + 12U);
	vec_hex("stream", buf, w.n);
	fprintf(vec, "{\"tipo\": %d, \"seq\": 65534, \"t_ms\": 3000000001, \"fs\": 250, \"mask\": %d, \"n\": 3, "
		"\"ecg\": [0, 8192, 1234], \"pac\": [16383, 1, 4321]}", BANCO_STREAM_SEN, BANCO_SEN_ECG | BANCO_SEN_PAC);

	/* Stream con los canales del análisis de ECG (filtrado y marcas R) */
	banco_wr_init(&w, buf, sizeof(buf));
	banco_stream_begin(&w, 7U, 1000U, 250U, BANCO_SEN_ECG | BANCO_SEN_ECGF | BANCO_SEN_ECGR, 2U);
	const uint16_t smp2[6] = { 5000U, 8192U, 0U, 5010U, 9000U, 20U };

	for (int i = 0; i < 6; i++) {
		banco_put_u16(&w, smp2[i]);
	}
	CHECK(banco_sen_nch(BANCO_SEN_MASK_ALL) == 5U && banco_sen_per_msg(250U, BANCO_SEN_MASK_ALL) == 18U);
	vec_hex("stream_ecg", buf, w.n);
	fprintf(vec, "{\"mask\": %d, \"n\": 2, \"ecg\": [5000, 5010], \"ecgf\": [8192, 9000], \"ecgr\": [0, 20]}",
		BANCO_SEN_ECG | BANCO_SEN_ECGF | BANCO_SEN_ECGR);

	/* RTC */
	CHECK(banco_bcd2bin(0x59) == 59U && banco_bin2bcd(59) == 0x59 && banco_bin2bcd(7) == 0x07);
	const banco_rtc_t r = { .seg = 7, .min = 59, .hora = 23, .dia_sem = 3, .dia = 31, .mes = 12, .anio = 2026,
				.osf = 1, .temp_x100 = -275, .control = 0x1C, .status = 0x88 };

	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 11U, BANCO_OP_RTC_READ, BANCO_RC_OK, 0);
	banco_enc_rtc(&w, &r);
	CHECK(w.n == BANCO_RESP_HDR + BANCO_RTC_LEN);
	vec_hex("resp_rtc", buf, w.n);
	fprintf(vec, "{\"seq\": 11, \"op\": %d, \"seg\": 7, \"min\": 59, \"hora\": 23, \"dia_sem\": 3, \"dia\": 31, "
		"\"mes\": 12, \"anio\": 2026, \"osf\": 1, \"temp_x100\": -275, \"control\": 28, \"status\": 136}",
		BANCO_OP_RTC_READ);

	/* Batería: [crudo i16][config u16][v_pin f32][v_pack f32] */
	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 12U, BANCO_OP_BATT_READ, BANCO_RC_OK, 0);
	banco_put_u16(&w, (uint16_t)(int16_t)-16);
	banco_put_u16(&w, 0xC383U);
	banco_put_f32(&w, 2.75f);
	banco_put_f32(&w, 8.25f);
	vec_hex("resp_batt", buf, w.n);
	fprintf(vec, "{\"seq\": 12, \"op\": %d, \"crudo\": -16, \"config\": 50051, \"v_pin\": 2.75, \"v_pack\": 8.25}",
		BANCO_OP_BATT_READ);

	/* IMU: [dir][who][ax ay az gx gy gz temp] */
	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 13U, BANCO_OP_IMU_READ, BANCO_RC_OK, 0);
	banco_put_u8(&w, 0x6B);
	banco_put_u8(&w, 0x69);
	const int16_t imu[7] = { -16384, 1, 16384, -32768, 32767, 0, 400 };

	for (int i = 0; i < 7; i++) {
		banco_put_u16(&w, (uint16_t)imu[i]);
	}
	vec_hex("resp_imu", buf, w.n);
	fprintf(vec, "{\"seq\": 13, \"op\": %d, \"dir\": 107, \"who\": 105, \"ax\": -16384, \"ay\": 1, \"az\": 16384, "
		"\"gx\": -32768, \"gy\": 32767, \"gz\": 0, \"temp\": 400}", BANCO_OP_IMU_READ);

	/* Escaneo I2C */
	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 14U, BANCO_OP_I2C_SCAN, BANCO_RC_OK, 0);
	banco_put_u8(&w, 3U);
	banco_put_u8(&w, 0x3C);
	banco_put_u8(&w, 0x48);
	banco_put_u8(&w, 0x68);
	vec_hex("resp_scan", buf, w.n);
	fprintf(vec, "{\"seq\": 14, \"op\": %d, \"dirs\": [60, 72, 104]}", BANCO_OP_I2C_SCAN);

	/* SD: prueba con falla de comparación (rc IO, errno -5) y lista */
	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 15U, BANCO_OP_SD_TEST, BANCO_RC_IO, -5);
	banco_put_u8(&w, BANCO_SD_ET_COMPARAR);
	banco_put_u16(&w, 1024U);
	banco_put_u32(&w, 2345U);
	banco_put_u32(&w, 1234U);
	banco_put_u32(&w, 3U);
	banco_put_u32(&w, 1800U);
	vec_hex("resp_sd_test", buf, w.n);
	fprintf(vec, "{\"seq\": 15, \"op\": %d, \"rc\": %d, \"errno\": -5, \"etapa\": %d, \"kb\": 1024, "
		"\"ms_escritura\": 2345, \"ms_lectura\": 1234, \"distintos\": 3, \"libre_mb\": 1800}",
		BANCO_OP_SD_TEST, BANCO_RC_IO, BANCO_SD_ET_COMPARAR);

	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 16U, BANCO_OP_SD_LIST, BANCO_RC_OK, 0);
	banco_put_u8(&w, BANCO_SD_ET_NINGUNA);
	banco_put_u8(&w, 2U);
	banco_put_u32(&w, 512000U);
	banco_put_cstr(&w, "BANCO01.BIN");
	banco_put_u32(&w, 0xFFFFFFFFU);
	banco_put_cstr(&w, "SYSTEM~1");
	vec_hex("resp_sd_list", buf, w.n);
	fprintf(vec, "{\"seq\": 16, \"op\": %d, \"etapa\": 0, \"archivos\": [{\"nombre\": \"BANCO01.BIN\", "
		"\"bytes\": 512000, \"dir\": false}, {\"nombre\": \"SYSTEM~1\", \"dir\": true}]}", BANCO_OP_SD_LIST);

	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 17U, BANCO_OP_SD_BIN, BANCO_RC_OK, 0);
	banco_put_u8(&w, BANCO_SD_ET_NINGUNA);
	banco_put_u32(&w, 33U);
	banco_put_u32(&w, 33U * 512U);
	banco_put_u32(&w, 30500U);
	banco_put_cstr(&w, "BANCO07.BIN");
	vec_hex("resp_sd_bin", buf, w.n);
	fprintf(vec, "{\"seq\": 17, \"op\": %d, \"etapa\": 0, \"tramas\": 33, \"bytes\": 16896, \"ms\": 30500, "
		"\"nombre\": \"BANCO07.BIN\"}", BANCO_OP_SD_BIN);

	banco_wr_init(&w, buf, sizeof(buf));
	banco_resp_begin(&w, 18U, BANCO_OP_SD_INFO, BANCO_RC_OK, 0);
	banco_put_u8(&w, BANCO_SD_ET_NINGUNA);
	banco_put_u32(&w, 3862528U);
	banco_put_u32(&w, 512U);
	banco_put_u32(&w, 1884U);
	banco_put_u32(&w, 1870U);
	vec_hex("resp_sd_info", buf, w.n);
	fprintf(vec, "{\"seq\": 18, \"op\": %d, \"etapa\": 0, \"sectores\": 3862528, \"bytes_sector\": 512, "
		"\"total_mb\": 1884, \"libre_mb\": 1870}", BANCO_OP_SD_INFO);

	/* Órdenes nuevas tal como las arma el navegador. */
	uint8_t c[BANCO_CMD_MAX];

	banco_wr_init(&w, c, sizeof(c));
	banco_put_u8(&w, 21U);
	banco_put_u8(&w, BANCO_OP_BUZZER);
	banco_put_u16(&w, 2400U);
	banco_put_u16(&w, 1500U);
	vec_hex("cmd_buzzer", c, w.n);
	fprintf(vec, "{\"seq\": 21, \"op\": %d, \"hz\": 2400, \"ms\": 1500}", BANCO_OP_BUZZER);

	banco_wr_init(&w, c, sizeof(c));
	banco_put_u8(&w, 22U);
	banco_put_u8(&w, BANCO_OP_SEN_START);
	banco_put_u16(&w, 250U);
	banco_put_u8(&w, BANCO_SEN_ECG | BANCO_SEN_PDC);
	vec_hex("cmd_sen_start", c, w.n);
	fprintf(vec, "{\"seq\": 22, \"op\": %d, \"fs\": 250, \"mask\": %d}", BANCO_OP_SEN_START,
		BANCO_SEN_ECG | BANCO_SEN_PDC);

	banco_wr_init(&w, c, sizeof(c));
	banco_put_u8(&w, 23U);
	banco_put_u8(&w, BANCO_OP_RTC_SET);
	banco_put_u16(&w, 2026U);
	banco_put_u8(&w, 12U);
	banco_put_u8(&w, 7U);
	banco_put_u8(&w, 21U);
	banco_put_u8(&w, 58U);
	banco_put_u8(&w, 9U);
	banco_put_u8(&w, 1U);
	vec_hex("cmd_rtc_set", c, w.n);
	fprintf(vec, "{\"seq\": 23, \"op\": %d, \"anio\": 2026, \"mes\": 12, \"dia\": 7, \"hora\": 21, \"min\": 58, "
		"\"seg\": 9, \"dia_sem\": 1}", BANCO_OP_RTC_SET);

	banco_wr_init(&w, c, sizeof(c));
	banco_put_u8(&w, 24U);
	banco_put_u8(&w, BANCO_OP_OLED);
	banco_put_u8(&w, BANCO_OLED_TEXTO);
	banco_put_bytes(&w, "Hola|banco", 10);
	vec_hex("cmd_oled", c, w.n);
	fprintf(vec, "{\"seq\": 24, \"op\": %d, \"modo\": %d, \"texto\": \"Hola|banco\"}", BANCO_OP_OLED,
		BANCO_OLED_TEXTO);

	banco_wr_init(&w, c, sizeof(c));
	banco_put_u8(&w, 25U);
	banco_put_u8(&w, BANCO_OP_SD_BORRAR);
	banco_put_cstr(&w, "BANCO07.BIN");
	vec_hex("cmd_sd_borrar", c, w.n);
	fprintf(vec, "{\"seq\": 25, \"op\": %d, \"nombre\": \"BANCO07.BIN\"}", BANCO_OP_SD_BORRAR);

	banco_wr_init(&w, c, sizeof(c));
	banco_put_u8(&w, 26U);
	banco_put_u8(&w, BANCO_OP_I2C_LINEAS);
	banco_put_u8(&w, BANCO_LIN_SOLTAR);
	vec_hex("cmd_i2c_lineas", c, w.n);
	fprintf(vec, "{\"seq\": 26, \"op\": %d, \"modo\": %d}", BANCO_OP_I2C_LINEAS, BANCO_LIN_SOLTAR);

	uint8_t rb[32];
	const banco_lineas_t lin = { .modo = BANCO_LIN_SOLTAR, .conectado = 0U, .sda_alto_pm = 998U, .scl_alto_pm = 371U,
				     .sda_cambios = 12U, .scl_cambios = 65535U, .muestras = 1843210U, .ms = 221U };

	banco_wr_init(&w, rb, sizeof(rb));
	banco_resp_begin(&w, 26U, BANCO_OP_I2C_LINEAS, BANCO_RC_OK, 0);
	banco_enc_lineas(&w, &lin);
	if (w.n != 5U + BANCO_LINEAS_LEN) {
		fprintf(stderr, "BANCO_LINEAS_LEN no coincide con banco_enc_lineas (%u)\n", (unsigned)w.n);
		exit(1);
	}
	vec_hex("resp_i2c_lineas", rb, w.n);
	fprintf(vec, "{\"seq\": 26, \"op\": %d, \"modo\": %d, \"conectado\": 0, \"sda_alto_pm\": 998, "
		"\"scl_alto_pm\": 371, \"sda_cambios\": 12, \"scl_cambios\": 65535, \"muestras\": 1843210, \"ms\": 221}",
		BANCO_OP_I2C_LINEAS, BANCO_LIN_SOLTAR);
}

/* Tabla completa de parámetros (la prueba del navegador comprueba que la copia del simulador, data_banco/banco_sim.js,
 * es idéntica a la del firmware). */
static void dump_params(void)
{
	fprintf(vec, "\"params\": [");
	for (uint16_t i = 0; i < banco_param_count; i++) {
		const banco_param_def_t *d = &banco_param_defs[i];

		fprintf(vec, "%s\n    {\"id\": %u, \"tipo\": %u, \"grupo\": %u, \"def\": %g, \"min\": %g, \"max\": %g, "
			"\"nombre\": \"%s\", \"unidad\": \"%s\", \"opciones\": \"%s\"}", i ? "," : "", d->id, d->tipo, d->grupo,
			(double)d->def, (double)d->min, (double)d->max, d->nombre, d->unidad, d->opciones);
	}
	fprintf(vec, "\n], ");
}

int main(int argc, char **argv)
{
	const char *out = (argc > 1) ? argv[1] : "banco_vector.json";

	vec = fopen(out, "w");
	if (vec == NULL) {
		perror(out);
		return 2;
	}
	fprintf(vec, "{\"proto\": %d, ", BANCO_PROTO_VERSION);
	dump_params();
	fprintf(vec, "\"messages\": [");

	test_writer();
	test_status();
	test_resp();
	test_log();
	test_params();
	test_cmd_vector();
	test_fases();

	fprintf(vec, "%s\n]}\n", nvec ? "}" : "");
	fclose(vec);

	if (fails) {
		printf("test_banco_proto: %d FALLAS\n", fails);
		return 1;
	}
	printf("test_banco_proto: OK (%d mensajes en %s, %u parámetros)\n", nvec, out, (unsigned)banco_param_count);
	return 0;
}
