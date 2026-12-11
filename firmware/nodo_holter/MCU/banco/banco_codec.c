#include "banco_codec.h"

#include <math.h>
#include <string.h>

/* ---- Escritor ---------------------------------------------------------------------------------------- */
void banco_wr_init(banco_wr_t *w, uint8_t *buf, size_t cap)
{
	w->b = buf;
	w->cap = cap;
	w->n = 0;
	w->ovf = false;
}

static bool room(banco_wr_t *w, size_t len)
{
	if (w->ovf || w->n + len > w->cap) {
		w->ovf = true;
		return false;
	}
	return true;
}

void banco_put_u8(banco_wr_t *w, uint8_t v)
{
	if (room(w, 1)) {
		w->b[w->n++] = v;
	}
}

void banco_put_u16(banco_wr_t *w, uint16_t v)
{
	if (room(w, 2)) {
		w->b[w->n++] = (uint8_t)(v & 0xFFU);
		w->b[w->n++] = (uint8_t)(v >> 8);
	}
}

void banco_put_u32(banco_wr_t *w, uint32_t v)
{
	if (room(w, 4)) {
		for (int i = 0; i < 4; i++) {
			w->b[w->n++] = (uint8_t)((v >> (8 * i)) & 0xFFU);
		}
	}
}

void banco_put_f32(banco_wr_t *w, float v)
{
	uint32_t raw;

	memcpy(&raw, &v, sizeof(raw));
	banco_put_u32(w, raw);
}

void banco_put_bytes(banco_wr_t *w, const void *p, size_t len)
{
	if (len > 0U && room(w, len)) {
		memcpy(&w->b[w->n], p, len);
		w->n += len;
	}
}

void banco_put_cstr(banco_wr_t *w, const char *s)
{
	if (s != NULL) {
		banco_put_bytes(w, s, strlen(s));
	}
	banco_put_u8(w, 0);
}

uint16_t banco_get_u16(const uint8_t *p)
{
	return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

uint32_t banco_get_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

float banco_get_f32(const uint8_t *p)
{
	const uint32_t raw = banco_get_u32(p);
	float v;

	memcpy(&v, &raw, sizeof(v));
	return v;
}

/* ---- Mensajes ---------------------------------------------------------------------------------------- */
void banco_resp_begin(banco_wr_t *w, uint8_t seq, uint8_t op, int8_t rc, int16_t err)
{
	banco_put_u8(w, seq);
	banco_put_u8(w, op);
	banco_put_u8(w, (uint8_t)rc);
	banco_put_u16(w, (uint16_t)err);
}

void banco_status_begin(banco_wr_t *w, uint32_t t_ms)
{
	banco_put_u8(w, BANCO_PROTO_VERSION);
	banco_put_u32(w, t_ms);
}

size_t banco_blk_begin(banco_wr_t *w, uint8_t etapa, uint8_t estado, uint16_t ind)
{
	banco_put_u8(w, etapa);
	const size_t pos = w->n;

	banco_put_u8(w, 0);   /* longitud: la completa banco_blk_end() */
	banco_put_u8(w, estado);
	banco_put_u16(w, ind);
	return pos;
}

void banco_blk_end(banco_wr_t *w, size_t len_pos)
{
	if (w->ovf || len_pos >= w->n) {
		return;
	}
	const size_t len = w->n - len_pos - 1U;

	if (len > 0xFFU) {
		w->ovf = true;
		return;
	}
	w->b[len_pos] = (uint8_t)len;
}

void banco_enc_sys(banco_wr_t *w, const banco_sys_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_SYS, s->estado, s->ind);

	banco_put_u32(w, s->uptime_s);
	banco_put_u32(w, s->reset_cause);
	banco_put_u8(w, s->politica);
	banco_put_u16(w, s->ka_edad_ms);
	banco_put_u16(w, s->perdidas);
	banco_put_u8(w, s->ult_tipo);
	banco_put_u32(w, s->ult_t_s);
	banco_put_u8(w, s->ult_accion);
	banco_put_u8(w, s->conectado);
	banco_put_u16(w, s->log_perdidas);
	banco_blk_end(w, pos);
}

void banco_enc_alim(banco_wr_t *w, const banco_alim_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_ALIM, s->estado, s->ind);

	banco_put_u8(w, s->vcc);
	banco_put_u8(w, s->div);
	banco_put_u8(w, s->riel);
	banco_put_u32(w, s->vcc_s);
	banco_put_u32(w, s->riel_s);
	banco_blk_end(w, pos);
}

void banco_enc_act(banco_wr_t *w, const banco_act_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_ACT, s->estado, s->ind);

	banco_put_u16(w, s->bomba_x10);
	banco_put_u16(w, s->sello_x10);
	banco_put_u16(w, s->duty_valv_x10);
	banco_put_u8(w, s->logica);
	banco_put_u8(w, s->pol_bomba);
	banco_put_u8(w, s->pol_valv);
	banco_put_f32(w, s->hz_bomba);
	banco_put_f32(w, s->hz_valv);
	banco_put_u32(w, s->vaciado_ms);
	banco_blk_end(w, pos);
}

void banco_enc_io(banco_wr_t *w, const banco_io_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_IO, s->estado, s->ind);

	banco_put_u8(w, s->sw1);
	banco_put_u8(w, s->sw2);
	banco_put_u16(w, s->pulsos_sw1);
	banco_put_u16(w, s->pulsos_sw2);
	banco_blk_end(w, pos);
}

void banco_enc_ui(banco_wr_t *w, const banco_ui_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_UI, s->estado, s->ind);

	banco_put_u8(w, s->led);
	banco_put_u16(w, s->buzzer_hz);
	banco_put_u16(w, s->buzzer_ms);
	banco_blk_end(w, pos);
}

void banco_enc_sen(banco_wr_t *w, const banco_sen_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_SEN, s->estado, s->ind);

	banco_put_u8(w, s->corriendo);
	banco_put_u16(w, s->fs);
	banco_put_u8(w, s->mask);
	banco_put_u8(w, s->lo_mas);
	banco_put_u8(w, s->lo_menos);
	banco_put_u16(w, s->perdidos);
	banco_put_u16(w, s->ecg_mv);
	banco_put_u16(w, s->pdc_mv);
	banco_put_u16(w, s->pac_mv);
	banco_put_u16(w, (uint16_t)s->mmhg_x10);
	banco_blk_end(w, pos);
}

void banco_enc_ecg(banco_wr_t *w, const banco_ecg_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_ECG, s->estado, s->ind);

	banco_put_u8(w, s->activo);
	banco_put_u16(w, s->fc_lpm);
	banco_put_u32(w, s->latidos);
	banco_put_u16(w, s->rr_ms);
	banco_put_u16(w, s->rechazos);
	banco_put_u16(w, s->snr_x10);
	banco_put_u32(w, s->amp_uv);
	banco_put_u8(w, s->flags);
	banco_blk_end(w, pos);
}

void banco_enc_i2c(banco_wr_t *w, const banco_i2c_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_I2C, s->estado, s->ind);

	banco_put_u8(w, s->bus);
	banco_put_u8(w, s->encontrados);
	banco_put_u8(w, s->oled);
	banco_put_u8(w, s->imu_dir);
	banco_blk_end(w, pos);
}

void banco_enc_sd(banco_wr_t *w, const banco_sd_t *s)
{
	const size_t pos = banco_blk_begin(w, BANCO_ETAPA_SD, s->estado, s->ind);

	banco_put_u8(w, s->ocupada);
	banco_put_u8(w, s->ult_op);
	banco_put_u8(w, s->ult_etapa);
	banco_put_u16(w, (uint16_t)s->ult_errno);
	banco_put_u32(w, s->ult_ms);
	banco_blk_end(w, pos);
}

void banco_enc_rtc(banco_wr_t *w, const banco_rtc_t *r)
{
	banco_put_u8(w, r->seg);
	banco_put_u8(w, r->min);
	banco_put_u8(w, r->hora);
	banco_put_u8(w, r->dia_sem);
	banco_put_u8(w, r->dia);
	banco_put_u8(w, r->mes);
	banco_put_u16(w, r->anio);
	banco_put_u8(w, r->osf);
	banco_put_u16(w, (uint16_t)r->temp_x100);
	banco_put_u8(w, r->control);
	banco_put_u8(w, r->status);
}

void banco_stream_begin(banco_wr_t *w, uint16_t seq, uint32_t t_ms, uint16_t fs, uint8_t mask, uint8_t n)
{
	banco_put_u8(w, BANCO_STREAM_SEN);
	banco_put_u16(w, seq);
	banco_put_u32(w, t_ms);
	banco_put_u16(w, fs);
	banco_put_u8(w, mask);
	banco_put_u8(w, n);
}

unsigned banco_sen_nch(uint8_t mask)
{
	unsigned n = 0U;

	for (unsigned b = 0U; b < 5U; b++) {
		n += (mask >> b) & 1U;
	}
	return n;
}

uint8_t banco_sen_per_msg(uint16_t fs, uint8_t mask)
{
	const unsigned nch = banco_sen_nch(mask);

	if (nch == 0U || fs == 0U) {
		return 0U;
	}
	const unsigned cap = (BANCO_NOTIFY_MAX - BANCO_STREAM_HDR) / (2U * nch);
	unsigned n = (fs + 9U) / 10U;   /* ~100 ms por mensaje */

	if (n > cap) {
		n = cap;
	}
	return (uint8_t)(n == 0U ? 1U : n);
}

uint8_t banco_bcd2bin(uint8_t v)
{
	return (uint8_t)((v >> 4) * 10U + (v & 0x0FU));
}

uint8_t banco_bin2bcd(uint8_t v)
{
	return (uint8_t)(((v / 10U) << 4) | (v % 10U));
}

void banco_log_encode(banco_wr_t *w, uint8_t nivel, uint32_t t_ms, const char *txt, size_t len)
{
	if (len > BANCO_LOG_TXT_MAX) {
		len = BANCO_LOG_TXT_MAX;
		/* No partir un carácter UTF-8: retrocede mientras el primer byte que queda fuera sea de continuación. */
		while (len > 0U && (((uint8_t)txt[len]) & 0xC0U) == 0x80U) {
			len--;
		}
	}
	banco_put_u8(w, nivel);
	banco_put_u32(w, t_ms);
	banco_put_bytes(w, txt, len);
}

/* ---- Parámetros -------------------------------------------------------------------------------------- */
const banco_param_def_t banco_param_defs[] = {
#define BANCO_P_DEF_(id_, clave, tipo_, grupo_, def_, min_, max_, nombre_, unidad_, opciones_)             \
	{ .id = (id_), .tipo = (tipo_), .grupo = (grupo_), .def = (def_), .min = (min_), .max = (max_),       \
	  .nombre = (nombre_), .unidad = (unidad_), .opciones = (opciones_) },
	BANCO_PARAMS(BANCO_P_DEF_)
#undef BANCO_P_DEF_
};

const uint16_t banco_param_count = (uint16_t)(sizeof(banco_param_defs) / sizeof(banco_param_defs[0]));

int banco_param_index(uint16_t id)
{
	for (uint16_t i = 0; i < banco_param_count; i++) {
		if (banco_param_defs[i].id == id) {
			return (int)i;
		}
	}
	return -1;
}

bool banco_param_normalize(const banco_param_def_t *d, float v, float *out)
{
	if (!isfinite(v)) {
		return false;
	}
	if (d->tipo != BANCO_PTYPE_FLOAT) {
		v = roundf(v);
	}
	if (v < d->min) {
		v = d->min;
	}
	if (v > d->max) {
		v = d->max;
	}
	*out = v;
	return true;
}

bool banco_param_info_encode(banco_wr_t *w, uint16_t idx)
{
	if (idx >= banco_param_count) {
		return false;
	}
	const banco_param_def_t *d = &banco_param_defs[idx];

	banco_put_u16(w, idx);
	banco_put_u16(w, d->id);
	banco_put_u8(w, d->tipo);
	banco_put_u8(w, d->grupo);
	banco_put_f32(w, d->def);
	banco_put_f32(w, d->min);
	banco_put_f32(w, d->max);
	banco_put_cstr(w, d->nombre);
	banco_put_cstr(w, d->unidad);
	banco_put_cstr(w, d->opciones);
	return !w->ovf;
}

void banco_enc_lineas(banco_wr_t *w, const banco_lineas_t *s)
{
	banco_put_u8(w, s->modo);
	banco_put_u8(w, s->conectado);
	banco_put_u16(w, s->sda_alto_pm);
	banco_put_u16(w, s->scl_alto_pm);
	banco_put_u16(w, s->sda_cambios);
	banco_put_u16(w, s->scl_cambios);
	banco_put_u32(w, s->muestras);
	banco_put_u16(w, s->ms);
}
