#ifndef BANCO_CODEC_H_
#define BANCO_CODEC_H_

/* ============================================================================
 *  banco_codec.h — Armado de los mensajes del banco (C puro, se prueba en el PC: tests/test_banco_proto.c).
 *
 *  Escritor de bytes con desborde controlado (nunca escribe fuera del buffer: marca `ovf`), bloques de estado
 *  con su longitud y la tabla de parámetros (búsqueda, validación y descripción para el dashboard).
 * ============================================================================ */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "banco_proto.h"
#include "banco_params.h"

typedef struct {
	uint8_t *b;
	size_t   cap;
	size_t   n;
	bool     ovf;   /* algo no cupo: el mensaje no debe enviarse */
} banco_wr_t;

void banco_wr_init(banco_wr_t *w, uint8_t *buf, size_t cap);
void banco_put_u8(banco_wr_t *w, uint8_t v);
void banco_put_u16(banco_wr_t *w, uint16_t v);
void banco_put_u32(banco_wr_t *w, uint32_t v);
void banco_put_f32(banco_wr_t *w, float v);
void banco_put_bytes(banco_wr_t *w, const void *p, size_t len);
/* Texto con su '\0' final (para PARAM_INFO y SYS_INFO). NULL = texto vacío. */
void banco_put_cstr(banco_wr_t *w, const char *s);

/* Lectura Little-Endian de una orden (sin comprobar longitud: el llamador ya la comprobó). */
uint16_t banco_get_u16(const uint8_t *p);
uint32_t banco_get_u32(const uint8_t *p);
float    banco_get_f32(const uint8_t *p);

/* Respuesta: [seq][op][rc i8][errno i16]. Los datos se agregan después con banco_put_*. */
void banco_resp_begin(banco_wr_t *w, uint8_t seq, uint8_t op, int8_t rc, int16_t err);

/* Estado: [ver][t_ms]. */
void banco_status_begin(banco_wr_t *w, uint32_t t_ms);

/* Bloque de estado: devuelve la posición del byte `len`, que banco_blk_end() completa. */
size_t banco_blk_begin(banco_wr_t *w, uint8_t etapa, uint8_t estado, uint16_t ind);
void   banco_blk_end(banco_wr_t *w, size_t len_pos);

/* ---- Bloques de estado: los módulos llenan la estructura y estas funciones escriben el bloque completo ----
 * (formato en banco_proto.h). Así el firmware y la prueba en el PC usan exactamente el mismo código. */
typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint32_t uptime_s;
	uint32_t reset_cause;
	uint8_t  politica;
	uint16_t ka_edad_ms;
	uint16_t perdidas;
	uint8_t  ult_tipo;
	uint32_t ult_t_s;
	uint8_t  ult_accion;
	uint8_t  conectado;
	uint16_t log_perdidas;
} banco_sys_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint8_t  vcc, div, riel;
	uint32_t vcc_s, riel_s;
} banco_alim_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint16_t bomba_x10, sello_x10, duty_valv_x10;
	uint8_t  logica, pol_bomba, pol_valv;
	float    hz_bomba, hz_valv;
	uint32_t vaciado_ms;
} banco_act_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint8_t  sw1, sw2;
	uint16_t pulsos_sw1, pulsos_sw2;
} banco_io_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint8_t  led;
	uint16_t buzzer_hz;
	uint16_t buzzer_ms;
} banco_ui_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint8_t  corriendo;
	uint16_t fs;
	uint8_t  mask;
	uint8_t  lo_mas, lo_menos;
	uint16_t perdidos;
	uint16_t ecg_mv, pdc_mv, pac_mv;
	int16_t  mmhg_x10;
} banco_sen_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint8_t  activo;
	uint16_t fc_lpm;
	uint32_t latidos;
	uint16_t rr_ms;
	uint16_t rechazos;
	uint16_t snr_x10;
	uint32_t amp_uv;
	uint8_t  flags;
} banco_ecg_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint8_t  bus, encontrados, oled, imu_dir;
} banco_i2c_t;

typedef struct {
	uint8_t  estado;
	uint16_t ind;
	uint8_t  ocupada, ult_op, ult_etapa;
	int16_t  ult_errno;
	uint32_t ult_ms;
} banco_sd_t;

/* Fecha y hora del DS3231 (respuesta de RTC_READ y RTC_SET). */
typedef struct {
	uint8_t  seg, min, hora, dia_sem, dia, mes;
	uint16_t anio;
	uint8_t  osf;
	int16_t  temp_x100;
	uint8_t  control, status;
} banco_rtc_t;

void banco_enc_sys(banco_wr_t *w, const banco_sys_t *s);
void banco_enc_alim(banco_wr_t *w, const banco_alim_t *s);
void banco_enc_act(banco_wr_t *w, const banco_act_t *s);
void banco_enc_io(banco_wr_t *w, const banco_io_t *s);
void banco_enc_ui(banco_wr_t *w, const banco_ui_t *s);
void banco_enc_sen(banco_wr_t *w, const banco_sen_t *s);
void banco_enc_ecg(banco_wr_t *w, const banco_ecg_t *s);
void banco_enc_i2c(banco_wr_t *w, const banco_i2c_t *s);
void banco_enc_sd(banco_wr_t *w, const banco_sd_t *s);
void banco_enc_rtc(banco_wr_t *w, const banco_rtc_t *r);

/* Señales: encabezado [tipo][seq][t_ms][fs][mask][n]; las muestras se agregan con banco_put_u16. */
void banco_stream_begin(banco_wr_t *w, uint16_t seq, uint32_t t_ms, uint16_t fs, uint8_t mask, uint8_t n);

/* Canales en una máscara BANCO_SEN_* (0..5), contando los calculados (ECGF, ECGR). */
unsigned banco_sen_nch(uint8_t mask);

/* Muestras por canal que caben en un mensaje de STREAM, apuntando a ~10 mensajes por segundo. 0 si mask = 0. */
uint8_t banco_sen_per_msg(uint16_t fs, uint8_t mask);

/* Conversión del DS3231: BCD <-> binario. */
uint8_t banco_bcd2bin(uint8_t v);

/* Respuesta de BANCO_OP_I2C_LINEAS (formato en banco_proto.h). */
typedef struct {
	uint8_t  modo;
	uint8_t  conectado;    /* 1 = pines en manos del TWIM, 0 = sueltos */
	uint16_t sda_alto_pm;
	uint16_t scl_alto_pm;
	uint16_t sda_cambios;
	uint16_t scl_cambios;
	uint32_t muestras;
	uint16_t ms;
} banco_lineas_t;
void banco_enc_lineas(banco_wr_t *w, const banco_lineas_t *s);
uint8_t banco_bin2bcd(uint8_t v);

/* Log: [nivel][t_ms][texto]. El texto se corta en BANCO_LOG_TXT_MAX bytes sin partir un carácter UTF-8. */
void banco_log_encode(banco_wr_t *w, uint8_t nivel, uint32_t t_ms, const char *txt, size_t len);

/* ---- Parámetros ---- */
extern const banco_param_def_t banco_param_defs[];
extern const uint16_t          banco_param_count;

/* Posición en la tabla del parámetro `id`, o -1 si no existe. */
int banco_param_index(uint16_t id);

/* Valida y ajusta un valor: false si es NaN/infinito. Redondea INT y ENUM al entero más cercano y lo deja
 * dentro de [min, max] (límite físico, ver banco_params.h). */
bool banco_param_normalize(const banco_param_def_t *d, float v, float *out);

/* Datos de la respuesta a BANCO_OP_PARAM_INFO para la posición `idx`. false si idx está fuera de la tabla. */
bool banco_param_info_encode(banco_wr_t *w, uint16_t idx);

#endif /* BANCO_CODEC_H_ */
