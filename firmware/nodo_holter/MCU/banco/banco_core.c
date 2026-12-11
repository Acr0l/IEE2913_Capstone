#include "banco_core.h"
#include "banco_act.h"
#include "banco_alim.h"
#include "banco_ble.h"
#include "banco_codec.h"
#include "banco_i2c.h"
#include "banco_io.h"
#include "banco_log.h"
#include "banco_sd.h"
#include "banco_sen.h"
#include "banco_ecg.h"
#include "banco_ui.h"
#include "banco_param.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <math.h>
#include <string.h>

LOG_MODULE_REGISTER(banco_core, LOG_LEVEL_INF);

#define CORE_STACK_SIZE    3072
#define CORE_PRIO          5
#define CORE_LOOP_MS       20      /* despertar máximo: keepalive, log y estado */
#define STATUS_MIN_GAP_MS  50      /* estado "en cada cambio", pero no más seguido que esto */
#define RESP_WAIT_MS       200     /* espera máxima de un permiso BLE para una respuesta */

K_THREAD_STACK_DEFINE(core_stack, CORE_STACK_SIZE);
static struct k_thread core_tid;

/* ---- Cola de órdenes: las de BLE y las internas (enlace, PARO local) por el mismo camino ---------------- */
enum { SRC_BLE = 0, SRC_INT };
enum { INT_LINK_UP = 1, INT_LINK_DOWN, INT_PARO_LOCAL };

typedef struct {
	uint8_t src;
	uint8_t len;
	uint8_t b[BANCO_CMD_MAX];
} cmd_item_t;

K_MSGQ_DEFINE(cmd_q, sizeof(cmd_item_t), 8, 4);

/* ---- Estado del enlace y del keepalive ------------------------------------------------------------------- */
static atomic_t link_up;
static atomic_t ka_ms;          /* k_uptime_get_32() del último keepalive */
static atomic_t ka_seen;        /* hubo al menos uno desde que subió el enlace */
static atomic_t status_dirty;
static uint32_t link_up_ms;
static bool     ka_lost;        /* ya se aplicó la política por esta pérdida de keepalive */
static uint32_t reset_cause;

static uint16_t losses;
static uint8_t  last_loss_type = BANCO_PERDIDA_NINGUNA;
static uint32_t last_loss_s;
static uint8_t  last_loss_action = BANCO_ACCION_NINGUNA;

static uint8_t tx[BANCO_NOTIFY_MAX];

/* ---- API desde otros contextos ---------------------------------------------------------------------------- */
int banco_core_post(const uint8_t *cmd, uint8_t len)
{
	cmd_item_t it = { .src = SRC_BLE, .len = len };

	if (len > sizeof(it.b)) {
		return -EINVAL;
	}
	memcpy(it.b, cmd, len);
	return (k_msgq_put(&cmd_q, &it, K_NO_WAIT) == 0) ? 0 : -ENOMEM;
}

static void post_internal(uint8_t what)
{
	cmd_item_t it = { .src = SRC_INT, .len = 1, .b = { what } };

	if (k_msgq_put(&cmd_q, &it, K_NO_WAIT) != 0) {
		/* Cola llena: el núcleo la está vaciando; una pérdida de enlace igual se detecta por el keepalive. */
		atomic_set(&status_dirty, 1);
	}
}

void banco_core_keepalive(void)
{
	atomic_set(&ka_ms, (atomic_val_t)k_uptime_get_32());
	atomic_set(&ka_seen, 1);
}

void banco_core_link(bool up)
{
	atomic_set(&link_up, up ? 1 : 0);
	post_internal(up ? INT_LINK_UP : INT_LINK_DOWN);
}

void banco_core_paro_local(void)
{
	post_internal(INT_PARO_LOCAL);
}

void banco_core_status_dirty(void)
{
	atomic_set(&status_dirty, 1);
}

/* ---- Pérdida del enlace -------------------------------------------------------------------------------------- */
static const char *const politica_txt[] = { "mantener", "parar bomba", "apagar y vaciar" };

static void on_loss(uint8_t tipo)
{
	const int32_t pol = banco_param_get_i(BANCO_P_POLITICA_ENLACE);
	const bool active = banco_act_any_active();

	losses++;
	last_loss_type = tipo;
	last_loss_s = k_uptime_get_32() / 1000U;
	last_loss_action = active ? (uint8_t)pol : BANCO_ACCION_NINGUNA;

	if (!active) {
		LOG_WRN("Pérdida del %s: sin actuadores activos, nada que hacer",
			tipo == BANCO_PERDIDA_BLE ? "enlace BLE" : "keepalive del dashboard");
		return;
	}
	LOG_WRN("Pérdida del %s con actuadores activos: política «%s»",
		tipo == BANCO_PERDIDA_BLE ? "enlace BLE" : "keepalive del dashboard",
		(pol >= 0 && pol <= 2) ? politica_txt[pol] : "?");
	if (pol == BANCO_POLITICA_PARAR_BOMBA) {
		banco_act_stop_pump();
	} else if (pol == BANCO_POLITICA_APAGAR) {
		banco_act_vent();
	}
	atomic_set(&status_dirty, 1);
}

/* ms desde el último keepalive (o desde que subió el enlace, si todavía no llega ninguno). */
static uint32_t ka_age_ms(void)
{
	const uint32_t now = k_uptime_get_32();
	const uint32_t ref = atomic_get(&ka_seen) ? (uint32_t)atomic_get(&ka_ms) : link_up_ms;

	return now - ref;
}

static bool ka_expired(void)
{
	return atomic_get(&link_up) && ka_age_ms() > (uint32_t)banco_param_get_i(BANCO_P_KA_PLAZO_MS);
}

static void keepalive_check(void)
{
	if (!atomic_get(&link_up)) {
		return;
	}
	if (!ka_expired()) {
		ka_lost = false;   /* volvió el keepalive: una próxima pérdida se vuelve a atender */
		return;
	}
	if (!ka_lost && banco_act_any_active()) {
		ka_lost = true;
		on_loss(BANCO_PERDIDA_KEEPALIVE);
	}
}

/* ---- Estado ---------------------------------------------------------------------------------------------------- */
static void sys_status(banco_wr_t *w)
{
	banco_sys_t s = {
		.estado = BANCO_EST_ENCENDIDA,
		.uptime_s = k_uptime_get_32() / 1000U,
		.reset_cause = reset_cause,
		.politica = (uint8_t)banco_param_get_i(BANCO_P_POLITICA_ENLACE),
		.ka_edad_ms = 0xFFFFU,
		.perdidas = losses,
		.ult_tipo = last_loss_type,
		.ult_t_s = last_loss_s,
		.ult_accion = last_loss_action,
		.conectado = atomic_get(&link_up) ? 1U : 0U,
		.log_perdidas = (uint16_t)MIN(banco_log_dropped(), 0xFFFFU),
	};

	if (banco_act_any_active() && ka_expired()) {
		s.ind |= BANCO_IND_SYS_SIN_KEEPALIVE;
	}
	if (s.log_perdidas > 0U) {
		s.ind |= BANCO_IND_SYS_LOG_PERDIDO;
	}
	if (atomic_get(&link_up) && atomic_get(&ka_seen)) {
		s.ka_edad_ms = (uint16_t)MIN(ka_age_ms(), 0xFFFEU);
	}
	banco_enc_sys(w, &s);
}

static bool publish_status(void)
{
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_status_begin(&w, k_uptime_get_32());
	sys_status(&w);
	banco_alim_status(&w);
	banco_act_status(&w);
	banco_io_status(&w);
	banco_ui_status(&w);
	banco_sen_status(&w);
	banco_ecg_status(&w);
	banco_i2c_status(&w);
	banco_sd_status(&w);
	if (w.ovf) {
		LOG_ERR("El estado no cabe en %u B", (unsigned)sizeof(tx));
		return true;   /* no reintentar: es un error de programación */
	}
	return banco_ble_send(BANCO_CH_STATUS, tx, (uint16_t)w.n, K_NO_WAIT) == 0;
}

/* ---- Órdenes ----------------------------------------------------------------------------------------------------- */
static int8_t rc_of(int err)
{
	switch (err) {
	case 0:          return BANCO_RC_OK;
	case -EINVAL:
	case -ENOENT:    return BANCO_RC_ARG;
	case -ENODEV:
	case -ENOTSUP:
	case -ESHUTDOWN: return BANCO_RC_HW;
	case -EBUSY:     return BANCO_RC_BUSY;
	case -ETIMEDOUT:
	case -EAGAIN:    return BANCO_RC_TIMEOUT;
	default:         return BANCO_RC_IO;
	}
}

static void reply(banco_wr_t *w)
{
	if (w->ovf) {
		LOG_ERR("Respuesta demasiado larga");
		return;
	}
	const int rc = banco_ble_send(BANCO_CH_RESP, tx, (uint16_t)w->n, K_MSEC(RESP_WAIT_MS));

	if (rc != 0 && rc != -ENOTCONN) {
		LOG_WRN("Respuesta no enviada (rc=%d)", rc);
	}
}

/* Respuesta sin datos con el resultado de `err` (errno negativo o 0). */
static void reply_rc(uint8_t seq, uint8_t op, int err)
{
	if (seq == 0U) {
		return;
	}
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_resp_begin(&w, seq, op, rc_of(err), (int16_t)err);
	reply(&w);
}

static void do_sys_info(uint8_t seq)
{
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_resp_begin(&w, seq, BANCO_OP_SYS_INFO, BANCO_RC_OK, 0);
	banco_put_u8(&w, BANCO_PROTO_VERSION);
	banco_put_u8(&w, HOLTER_FW_MAJOR);
	banco_put_u8(&w, HOLTER_FW_MINOR);
	banco_put_u8(&w, HOLTER_FW_PATCH);
	banco_put_u32(&w, reset_cause);
	banco_put_u32(&w, k_uptime_get_32());
	banco_put_u16(&w, banco_param_count);
	banco_put_cstr(&w, "banco " __DATE__ " " __TIME__);
	reply(&w);
}

static void do_param_reply(uint8_t seq, uint8_t op, uint16_t id, float v)
{
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_resp_begin(&w, seq, op, BANCO_RC_OK, 0);
	banco_put_u16(&w, id);
	banco_put_f32(&w, v);
	reply(&w);
}

/* Orden con datos: la función agrega los datos a la respuesta ya empezada si termina bien. */
static void reply_with(uint8_t seq, uint8_t op, int (*fn)(banco_wr_t *w))
{
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_resp_begin(&w, seq, op, BANCO_RC_OK, 0);
	const int err = fn(&w);

	atomic_set(&status_dirty, 1);
	if (err != 0) {
		reply_rc(seq, op, err);
	} else if (seq != 0U) {
		reply(&w);
	}
}

static void do_sen_start(uint8_t seq, uint8_t op, uint16_t fs, uint8_t mask)
{
	const int err = banco_sen_start(fs, mask);

	atomic_set(&status_dirty, 1);
	if (err != 0 || seq == 0U) {
		reply_rc(seq, op, err);
		return;
	}
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_resp_begin(&w, seq, op, BANCO_RC_OK, 0);
	banco_put_u16(&w, banco_sen_fs());
	banco_put_u8(&w, banco_sen_mask());
	banco_put_u8(&w, banco_sen_per_msg_now());
	reply(&w);
}

static void do_prs_cero(uint8_t seq, uint8_t op)
{
	const float mv = banco_sen_pdc_mv();
	float applied = 0.0f;
	int err = isnan(mv) ? -EAGAIN : banco_param_set(BANCO_P_PRS_CERO_MV, mv, &applied);

	if (err == 0) {
		LOG_INF("Cero de presión = %.1f mV (media DC actual)", (double)applied);
	}
	atomic_set(&status_dirty, 1);
	if (err != 0 || seq == 0U) {
		reply_rc(seq, op, err);
		return;
	}
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_resp_begin(&w, seq, op, BANCO_RC_OK, 0);
	banco_put_f32(&w, applied);
	reply(&w);
}

static void do_rtc_set(uint8_t seq, uint8_t op, const uint8_t *a, uint8_t na)
{
	banco_wr_t w;

	banco_wr_init(&w, tx, sizeof(tx));
	banco_resp_begin(&w, seq, op, BANCO_RC_OK, 0);
	const int err = banco_i2c_rtc_set(&w, a, na);

	atomic_set(&status_dirty, 1);
	if (err != 0) {
		reply_rc(seq, op, err);
	} else if (seq != 0U) {
		reply(&w);
	}
}

/* Un cambio de parámetro que afecta a un recurso ya encendido se aplica en caliente. */
static void param_changed(uint16_t id)
{
	const int i = banco_param_index(id);

	if (i >= 0 && banco_param_defs[i].grupo == BANCO_GRUPO_ACT) {
		banco_act_reapply();
	}
	if (id == BANCO_P_SW2_PULL || id == BANCO_P_SW2_ACTIVO) {
		banco_io_reapply();
	}
}

static void dispatch(const uint8_t *b, uint8_t len)
{
	const uint8_t seq = b[0];
	const uint8_t op = b[1];
	const uint8_t *a = &b[BANCO_CMD_HDR];
	const uint8_t na = len - BANCO_CMD_HDR;
	int err = 0;

#define NEED(n)                                     \
	do {                                        \
		if (na < (n)) {                     \
			reply_rc(seq, op, -EINVAL); \
			return;                     \
		}                                   \
	} while (0)

	switch (op) {
	case BANCO_OP_PARO:
		LOG_WRN("PARO desde el dashboard");
		banco_act_vent();
		banco_ui_quiet();
		break;
	case BANCO_OP_KEEPALIVE:
		banco_core_keepalive();
		return;   /* sin respuesta */
	case BANCO_OP_STATUS:
		atomic_set(&status_dirty, 1);
		break;
	case BANCO_OP_SYS_INFO:
		if (seq != 0U) {
			do_sys_info(seq);
		}
		return;
	case BANCO_OP_PARAM_INFO: {
		NEED(2);
		banco_wr_t w;

		banco_wr_init(&w, tx, sizeof(tx));
		banco_resp_begin(&w, seq, op, BANCO_RC_OK, 0);
		if (!banco_param_info_encode(&w, banco_get_u16(a))) {
			reply_rc(seq, op, -EINVAL);
		} else if (seq != 0U) {
			reply(&w);
		}
		return;
	}
	case BANCO_OP_PARAM_GET: {
		NEED(2);
		const uint16_t id = banco_get_u16(a);

		if (banco_param_index(id) < 0) {
			reply_rc(seq, op, -ENOENT);
		} else if (seq != 0U) {
			do_param_reply(seq, op, id, banco_param_get(id));
		}
		return;
	}
	case BANCO_OP_PARAM_SET: {
		NEED(6);
		const uint16_t id = banco_get_u16(a);
		float applied;

		err = banco_param_set(id, banco_get_f32(&a[2]), &applied);
		if (err != 0) {
			reply_rc(seq, op, err);
			return;
		}
		LOG_INF("Parámetro %u = %g", id, (double)applied);
		param_changed(id);
		atomic_set(&status_dirty, 1);
		if (seq != 0U) {
			do_param_reply(seq, op, id, applied);
		}
		return;
	}
	case BANCO_OP_PARAM_DEFAULTS:
		banco_param_defaults();
		banco_act_reapply();
		banco_io_reapply();
		LOG_INF("Parámetros en los valores por defecto (producción, salvo SW2)");
		break;
	case BANCO_OP_VCC:
		NEED(1);
		if (a[0] != 0U) {
			err = banco_alim_vcc(true);
			if (err == 0) {
				err = banco_i2c_vcc_on();
			}
		} else {
			banco_i2c_vcc_off();
			err = banco_alim_vcc(false);
		}
		break;
	case BANCO_OP_BATT_DIV:
		NEED(1);
		err = banco_alim_batt_div(a[0] != 0U);
		break;
	case BANCO_OP_RAIL:
		NEED(1);
		err = banco_act_rail(a[0] != 0U);
		break;
	case BANCO_OP_PUMP:
		NEED(2);
		err = banco_act_pump(banco_get_u16(a));
		break;
	case BANCO_OP_VALVE:
		NEED(3);
		err = (a[0] == 0U) ? banco_act_valve_seal(banco_get_u16(&a[1]))
		    : (a[0] == 1U) ? banco_act_valve_duty(banco_get_u16(&a[1])) : -EINVAL;
		break;
	case BANCO_OP_ACT_ZERO:
		banco_act_zero();
		break;
	case BANCO_OP_VENT:
		banco_act_vent();
		break;
	case BANCO_OP_LED_ROJO:
		NEED(1);
		err = banco_ui_led(a[0] != 0U);
		break;
	case BANCO_OP_BUZZER:
		NEED(4);
		err = banco_ui_buzzer(banco_get_u16(a), banco_get_u16(&a[2]));
		break;
	case BANCO_OP_SEN_START:
		NEED(3);
		do_sen_start(seq, op, banco_get_u16(a), a[2]);
		return;
	case BANCO_OP_SEN_STOP:
		banco_sen_stop();
		break;
	case BANCO_OP_PRS_CERO:
		do_prs_cero(seq, op);
		return;
	case BANCO_OP_I2C_SCAN:
		reply_with(seq, op, banco_i2c_scan);
		return;
	case BANCO_OP_BATT_READ:
		reply_with(seq, op, banco_i2c_batt);
		return;
	case BANCO_OP_RTC_READ:
		reply_with(seq, op, banco_i2c_rtc_read);
		return;
	case BANCO_OP_RTC_SET:
		do_rtc_set(seq, op, a, na);
		return;
	case BANCO_OP_IMU_READ:
		reply_with(seq, op, banco_i2c_imu);
		return;
	case BANCO_OP_OLED:
		NEED(1);
		err = banco_i2c_oled(a[0], (const char *)&a[1], (uint8_t)(na - 1U));
		break;
	case BANCO_OP_I2C_RECOVER:
		err = banco_i2c_recover();
		break;
	case BANCO_OP_I2C_LINEAS: {
		NEED(1);
		banco_wr_t w;

		banco_wr_init(&w, tx, sizeof(tx));
		banco_resp_begin(&w, seq, op, BANCO_RC_OK, 0);
		err = banco_i2c_lineas(&w, a[0]);
		atomic_set(&status_dirty, 1);
		if (err != 0) {
			reply_rc(seq, op, err);
		} else if (seq != 0U) {
			reply(&w);
		}
		return;
	}
	case BANCO_OP_SD_INFO:
	case BANCO_OP_SD_TEST:
	case BANCO_OP_SD_BIN:
	case BANCO_OP_SD_LIST:
	case BANCO_OP_SD_BORRAR:
		err = banco_sd_post(seq, op, a, na);
		atomic_set(&status_dirty, 1);
		if (err != 0) {
			reply_rc(seq, op, err);
		}
		return;   /* la respuesta la envía el hilo de la SD al terminar */
	default:
		if (seq != 0U) {
			banco_wr_t w;

			banco_wr_init(&w, tx, sizeof(tx));
			banco_resp_begin(&w, seq, op, BANCO_RC_OP, -ENOTSUP);
			reply(&w);
		}
		return;
	}
#undef NEED
	atomic_set(&status_dirty, 1);
	reply_rc(seq, op, err);
}

static void handle_internal(uint8_t what)
{
	switch (what) {
	case INT_LINK_UP:
		link_up_ms = k_uptime_get_32();
		atomic_set(&ka_seen, 0);
		ka_lost = false;
		break;
	case INT_LINK_DOWN:
		on_loss(BANCO_PERDIDA_BLE);
		break;
	case INT_PARO_LOCAL:
		banco_act_vent();
		break;
	default:
		break;
	}
	atomic_set(&status_dirty, 1);
}

/* ---- Hilo ---------------------------------------------------------------------------------------------------------- */
static void core_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	static cmd_item_t it;
	int64_t last_status = 0;

	for (;;) {
		if (k_msgq_get(&cmd_q, &it, K_MSEC(CORE_LOOP_MS)) == 0) {
			if (it.src == SRC_INT) {
				handle_internal(it.b[0]);
			} else if (it.len >= BANCO_CMD_HDR) {
				dispatch(it.b, it.len);
			}
		}

		keepalive_check();
		(void)banco_log_pump(4);

		const int64_t now = k_uptime_get();
		const int64_t period = banco_param_get_i(BANCO_P_ESTADO_MS);
		const bool due = (now - last_status) >= period ||
				 (atomic_get(&status_dirty) && (now - last_status) >= STATUS_MIN_GAP_MS);

		if (due && banco_ble_connected()) {
			atomic_set(&status_dirty, 0);
			if (publish_status()) {
				last_status = now;
			} else {
				atomic_set(&status_dirty, 1);   /* sin permiso BLE ahora: en la próxima vuelta */
			}
		}
	}
}

void banco_core_init(void)
{
	if (hwinfo_get_reset_cause(&reset_cause) == 0) {
		(void)hwinfo_clear_reset_cause();
	}
	k_thread_create(&core_tid, core_stack, CORE_STACK_SIZE, core_thread, NULL, NULL, NULL, CORE_PRIO, 0,
			K_NO_WAIT);
	k_thread_name_set(&core_tid, "banco_core");
}
