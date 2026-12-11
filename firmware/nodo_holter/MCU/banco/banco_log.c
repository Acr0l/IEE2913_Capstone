#include "banco_log.h"
#include "banco_ble.h"
#include "banco_codec.h"
#include "banco_param.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_msg.h>
#include <string.h>

#define LOG_Q_LEN 16

typedef struct {
	uint8_t  nivel;
	uint8_t  len;
	uint32_t t_ms;
	char     txt[BANCO_LOG_TXT_MAX];
} log_line_t;

K_MSGQ_DEFINE(log_q, sizeof(log_line_t), LOG_Q_LEN, 4);
static atomic_t dropped;

uint32_t banco_log_dropped(void)
{
	return (uint32_t)atomic_get(&dropped);
}

int banco_log_pump(int max)
{
	static log_line_t l;
	static uint8_t buf[BANCO_NOTIFY_MAX];
	int sent = 0;

	while (sent < max && banco_ble_ready_for(BANCO_CH_LOG)) {
		if (k_msgq_get(&log_q, &l, K_NO_WAIT) != 0) {
			break;
		}
		banco_wr_t w;

		banco_wr_init(&w, buf, sizeof(buf));
		banco_log_encode(&w, l.nivel, l.t_ms, l.txt, l.len);
		if (!w.ovf) {
			(void)banco_ble_send(BANCO_CH_LOG, buf, (uint16_t)w.n, K_NO_WAIT);
		}
		sent++;
	}
	return sent;
}

#if defined(CONFIG_LOG) && defined(CONFIG_LOG_OUTPUT)

/* Línea en armado: la escribe solo el backend (un único hilo, el del logger). */
static log_line_t cur;
static bool panic_mode;

static void line_flush(void)
{
	if (cur.len == 0U) {
		return;
	}
	cur.t_ms = k_uptime_get_32();
	if (k_msgq_put(&log_q, &cur, K_NO_WAIT) != 0) {
		atomic_inc(&dropped);
	}
	cur.len = 0;
}

static int out_cb(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);
	for (size_t i = 0; i < length; i++) {
		const char c = (char)data[i];

		if (c == '\r') {
			continue;
		}
		if (c == '\n') {
			line_flush();
			continue;
		}
		if (cur.len < sizeof(cur.txt)) {
			cur.txt[cur.len++] = c;
		}
	}
	return (int)length;
}

static uint8_t out_buf[64];
LOG_OUTPUT_DEFINE(banco_log_output, out_cb, out_buf, sizeof(out_buf));

static void be_process(const struct log_backend *const backend, union log_msg_generic *msg)
{
	ARG_UNUSED(backend);
	if (panic_mode) {
		return;
	}
	const uint8_t lvl = log_msg_get_level(&msg->log);

	/* LOG_LEVEL_ERR = 1 ... LOG_LEVEL_DBG = 4, igual que BANCO_LOG_*. Mensajes sin nivel (printk) no van. */
	if (lvl == LOG_LEVEL_NONE || lvl > (uint8_t)banco_param_get_i(BANCO_P_LOG_NIVEL)) {
		return;
	}
	cur.nivel = lvl;
	cur.len = 0;

	log_format_func_t fn = log_format_func_t_get(LOG_OUTPUT_TEXT);

	fn(&banco_log_output, &msg->log, 0U);   /* "módulo: texto\n", sin hora ni colores: la hora va aparte */
	log_output_flush(&banco_log_output);
	line_flush();
}

static void be_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
	panic_mode = true;
}

static void be_dropped(const struct log_backend *const backend, uint32_t cnt)
{
	ARG_UNUSED(backend);
	atomic_add(&dropped, (atomic_val_t)cnt);
}

static void be_init(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static const struct log_backend_api banco_log_api = {
	.process = be_process,
	.panic = be_panic,
	.init = be_init,
	.dropped = be_dropped,
};

LOG_BACKEND_DEFINE(banco_log_backend, banco_log_api, true);

#endif /* CONFIG_LOG && CONFIG_LOG_OUTPUT */
