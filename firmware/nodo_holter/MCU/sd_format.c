#include "sd_format.h"
#include "crc16.h"

#include <string.h>

static void put16(uint8_t *b, size_t off, uint16_t v)
{
	b[off] = (uint8_t)(v & 0xFFU);
	b[off + 1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *b, size_t off, uint32_t v)
{
	b[off] = (uint8_t)(v & 0xFFU);
	b[off + 1] = (uint8_t)((v >> 8) & 0xFFU);
	b[off + 2] = (uint8_t)((v >> 16) & 0xFFU);
	b[off + 3] = (uint8_t)(v >> 24);
}

void sdf_finish(uint8_t f[SDF_FRAME_SIZE], uint8_t type, uint8_t flags, uint32_t t_unix, uint32_t idx)
{
	f[0] = SDF_SYNC;
	f[1] = (uint8_t)(((type & 0x0FU) << 4) | (flags & 0x0FU));
	put32(f, 2, t_unix);
	put32(f, 6, idx);
	put16(f, SDF_CRC_OFF, crc16_ccitt(f, SDF_CRC_OFF));
}

/* Payload del encabezado (offsets desde f[10]):
 *    0 "HOLTER" | 6 versión u8 | 8 device_id[8] | 16 session_id u32 | 20 start_epoch u32 | 24 time_source u8 |
 *   26 fs_hz u16 | 28 adc_bits u8 | 29 channel_mask u8 | 30 uv_per_code_x1000 u32 | 34 muestras ECG por trama u16 |
 *   36 thr[6] u16 | 48 fw[3] | 51 battery_pct u8 | 52 free_mb u32 | 56 prs_fs_hz u16 |
 *   v3: 58 file_seq u8 | 60 prs_zero_mv_x100 u32 | 64 prs_mv_per_mmhg_x10000 u32 | 68 prs_ac_gain_x100 u16 |
 *   70 prs_hw_cut_x10 u16 */
void sdf_build_header(uint8_t f[SDF_FRAME_SIZE], uint32_t t_unix, const struct sdf_header_info *h)
{
	uint8_t *p = &f[SDF_HEADER_LEN];

	memset(f, 0, SDF_FRAME_SIZE);
	memcpy(&p[0], "HOLTER", 6);
	p[6] = SDF_FORMAT_VERSION;
	memcpy(&p[8], h->device_id, 8);
	put32(p, 16, h->session_id);
	put32(p, 20, h->start_epoch);
	p[24] = h->time_source;
	put16(p, 26, h->fs_hz);
	p[28] = h->adc_bits;
	p[29] = h->channel_mask;
	put32(p, 30, h->uv_per_code_x1000);
	put16(p, 34, SDF_ECG_PER_FRAME);
	for (unsigned i = 0; i < SDF_THR_COUNT; i++) {
		put16(p, 36 + 2U * i, h->thr[i]);
	}
	memcpy(&p[48], h->fw, 3);
	p[51] = h->battery_pct;
	put32(p, 52, h->free_mb);
	put16(p, 56, h->prs_fs_hz);
	/* Versión 3 */
	p[58] = h->file_seq;
	put32(p, 60, h->prs_zero_mv_x100);
	put32(p, 64, h->prs_mv_per_mmhg_x10000);
	put16(p, 68, h->prs_ac_gain_x100);
	put16(p, 70, h->prs_hw_cut_x10);
	sdf_finish(f, SDF_TYPE_HEADER, 0, t_unix, 0);
}

/* Payload de la trama de cierre (offsets desde f[10]):
 *    0 end_epoch u32 | 4 reason u8 | 8 total_samples u32 | 12 frames u32 | 16 dropped_blocks u32 |
 *   20 write_errors u32 | 24 max_latency_ms u32 |
 *   28 prs_valid_day u16 | 30 prs_total_day u16 | 32 prs_valid_night u16 | 34 prs_total_night u16 |
 *   36 cyc_skipped_guard u16 | 38 cyc_skipped_late u16 | 40 cyc_aborted u16 | 42 cyc_retries u16 |
 *   44 aborted_by_fault[SDF_FAULT_SLOTS] u16 (44..61) | 62 safety_aborts u16 |
 *   64 dropped_ecg u32 | 68 dropped_prs u32 | 72 dropped_events u32 | 76 min_pack_mv u16 | 78 saadc_hw_timeouts u16 */
void sdf_build_close(uint8_t f[SDF_FRAME_SIZE], uint32_t t_unix, const struct sdf_close_info *c)
{
	uint8_t *p = &f[SDF_HEADER_LEN];

	memset(f, 0, SDF_FRAME_SIZE);
	put32(p, 0, c->end_epoch);
	p[4] = c->reason;
	put32(p, 8, c->total_samples);
	put32(p, 12, c->frames);
	put32(p, 16, c->dropped_blocks);
	put32(p, 20, c->write_errors);
	put32(p, 24, c->max_latency_ms);
	put16(p, 28, c->prs_valid_day);
	put16(p, 30, c->prs_total_day);
	put16(p, 32, c->prs_valid_night);
	put16(p, 34, c->prs_total_night);
	put16(p, 36, c->cyc_skipped_guard);
	put16(p, 38, c->cyc_skipped_late);
	put16(p, 40, c->cyc_aborted);
	put16(p, 42, c->cyc_retries);
	for (unsigned i = 0; i < SDF_FAULT_SLOTS; i++) {
		put16(p, 44U + 2U * i, c->aborted_by_fault[i]);
	}
	put16(p, 62, c->safety_aborts);
	put32(p, 64, c->dropped_ecg);
	put32(p, 68, c->dropped_prs);
	put32(p, 72, c->dropped_events);
	put16(p, 76, c->min_pack_mv);
	put16(p, 78, c->saadc_hw_timeouts);
	sdf_finish(f, SDF_TYPE_CLOSE, 0, t_unix, 0);
}

void sdf_build_events(uint8_t f[SDF_FRAME_SIZE], uint32_t t_unix, uint32_t counter,
		      const struct sdf_event *ev, unsigned n)
{
	uint8_t *p = &f[SDF_HEADER_LEN];

	if (n > SDF_EVENTS_PER_FRAME) {
		n = SDF_EVENTS_PER_FRAME;
	}
	memset(f, 0, SDF_FRAME_SIZE);
	p[0] = (uint8_t)n;
	for (unsigned i = 0; i < n; i++) {
		uint8_t *r = &p[1 + i * SDF_EVENT_LEN];

		put32(r, 0, ev[i].t);
		r[4] = ev[i].kind;
		r[5] = ev[i].code;
		put16(r, 6, (uint16_t)ev[i].v[0]);
		put16(r, 8, (uint16_t)ev[i].v[1]);
		put16(r, 10, (uint16_t)ev[i].v[2]);
	}
	sdf_finish(f, SDF_TYPE_EVENTS, 0, t_unix, counter);
}

void sdf_build_pressure(uint8_t f[SDF_FRAME_SIZE], uint8_t flags, uint32_t t_unix, uint32_t idx,
			unsigned n, const uint16_t *dc, const uint16_t *ac)
{
	uint8_t *p = &f[SDF_HEADER_LEN];

	if (n > SDF_PRS_PER_FRAME) {
		n = SDF_PRS_PER_FRAME;
	}
	memset(f, 0, SDF_FRAME_SIZE);
	put16(p, 0, (uint16_t)n);
	for (unsigned i = 0; i < n; i++) {
		put16(p, 2U + 4U * i, dc[i]);
		put16(p, 4U + 4U * i, ac[i]);
	}
	sdf_finish(f, SDF_TYPE_PRESSURE, flags, t_unix, idx);
}

void sdf_ecg_begin(uint8_t f[SDF_FRAME_SIZE])
{
	memset(f, 0, SDF_HEADER_LEN);
	memset(&f[SDF_HEADER_LEN], 0xFF, SDF_PAYLOAD_LEN);   /* 0xFFFF = sin dato */
	memset(&f[SDF_CRC_OFF], 0, 2);
}

void sdf_ecg_put(uint8_t f[SDF_FRAME_SIZE], unsigned pos, const uint16_t *s, unsigned n)
{
	if (pos >= SDF_ECG_PER_FRAME) {
		return;
	}
	if (pos + n > SDF_ECG_PER_FRAME) {
		n = SDF_ECG_PER_FRAME - pos;
	}
	for (unsigned i = 0; i < n; i++) {
		put16(f, SDF_HEADER_LEN + 2U * (pos + i), s[i]);
	}
}

bool sdf_frame_ok(const uint8_t f[SDF_FRAME_SIZE])
{
	if (f[0] != SDF_SYNC) {
		return false;
	}
	const uint16_t crc = (uint16_t)(f[SDF_CRC_OFF] | ((uint16_t)f[SDF_CRC_OFF + 1] << 8));

	return crc == crc16_ccitt(f, SDF_CRC_OFF);
}
