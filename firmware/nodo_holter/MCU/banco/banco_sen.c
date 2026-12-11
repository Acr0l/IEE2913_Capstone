#include "banco_sen.h"
#include "banco_ble.h"
#include "banco_param.h"
#include "banco_ecg.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <math.h>
#include <string.h>

#include <nrfx.h>

LOG_MODULE_REGISTER(banco_sen, LOG_LEVEL_INF);

BUILD_ASSERT(BANCO_SEN_ECG_FS == ECG_SAMPLE_RATE_HZ, "el análisis de ECG del banco corre a la fs de producción");

#define SEN_STACK_SIZE   2048
#define SEN_PRIO         8        /* por debajo del núcleo (5) y del BLE */
#define CONV_MAX_US      3000U    /* 3 canales x 16 conversiones x (10 + 2) us = 0,6 ms; margen amplio */

/* SAADC.CH[n].CONFIG: ganancia 1/6, referencia interna 0,6 V, adquisición 10 us, single-ended, burst. */
#define CH_CONFIG  ((0U << 0) | (0U << 4) | (0U << 8) | (0U << 12) | (2U << 16) | (0U << 20) | (1U << 24))
#define PSELP(ain) ((uint32_t)(ain) + 1U)
#define RES_14BIT  3U
#define OVERSAMPLE_X16 4U

/* Saturación: cerca del tope alcanzable (VDD = 3,3 V) o de 0. */
#define SAT_HI_CODE ((uint16_t)(0.98f * (3300.0f * BANCO_SEN_CODES / BANCO_SEN_FULL_MV)))
#define SAT_LO_CODE ((uint16_t)(0.02f * (3300.0f * BANCO_SEN_CODES / BANCO_SEN_FULL_MV)))

static const struct gpio_dt_spec lo_mas = GPIO_DT_SPEC_GET(DT_ALIAS(leadoff1), gpios);
static const struct gpio_dt_spec lo_menos = GPIO_DT_SPEC_GET(DT_ALIAS(leadoff2), gpios);

K_THREAD_STACK_DEFINE(sen_stack, SEN_STACK_SIZE);
static struct k_thread sen_tid;
static K_SEM_DEFINE(tick_sem, 0, 1);
static struct k_timer tick_timer;

static K_MUTEX_DEFINE(sen_lock);   /* configuración (fs, mask) frente al hilo */
static volatile bool run;
static bool fresh;                 /* configuración nueva: el próximo mensaje empieza de cero */
static uint16_t cur_fs;
static uint8_t  cur_mask;
static uint8_t  cur_nch;
static uint8_t  per_msg;
static bool     ecg_on;            /* análisis de ECG activo (canal ECG a 250 Hz) */
static const uint8_t ain_of[3] = { SAADC_AIN_ECG, SAADC_AIN_NIBP_DC, SAADC_AIN_NIBP_AC };
static const uint8_t bit_of[3] = { BANCO_SEN_ECG, BANCO_SEN_PDC, BANCO_SEN_PAC };

/* Anillo para la SD. */
static uint16_t ring[3][BANCO_SEN_RING];
static uint8_t  ring_lo[BANCO_SEN_RING / 8U];
static atomic_t ring_head;

/* STREAM */
static uint8_t  msg[BANCO_NOTIFY_MAX];
static banco_wr_t mw;
static uint8_t  msg_n;
static uint16_t msg_seq;
static atomic_t dropped;

/* Medias del último medio segundo (para el estado). */
static uint32_t acc_sum[3];
static uint32_t acc_n;
static bool     acc_sat;
static atomic_t avg_mv[3];        /* mV x 1 */
static atomic_t avg_valid;        /* bits por canal */
static atomic_t sat_flag;
static atomic_t adc_err;

static volatile int16_t result[3];

static void tick_fn(struct k_timer *t)
{
	ARG_UNUSED(t);
	k_sem_give(&tick_sem);
}

static bool wait_evt(volatile uint32_t *evt, uint32_t max_us)
{
	for (uint32_t t = 0; t < max_us; t += 5U) {
		if (*evt) {
			return true;
		}
		k_busy_wait(5);
	}
	return *evt != 0U;
}

static void saadc_off(void)
{
	NRF_SAADC->ENABLE = 0;
	for (int i = 0; i < 8; i++) {
		NRF_SAADC->CH[i].PSELP = 0;
		NRF_SAADC->CH[i].PSELN = 0;
	}
}

static int saadc_setup(uint8_t mask)
{
	saadc_off();
	NRF_SAADC->INTENCLR = 0xFFFFFFFFU;
	NRF_SAADC->RESOLUTION = RES_14BIT;
	NRF_SAADC->OVERSAMPLE = OVERSAMPLE_X16;
	NRF_SAADC->SAMPLERATE = 0;   /* muestreo por la tarea SAMPLE */

	unsigned ch = 0;

	for (unsigned k = 0; k < 3U; k++) {
		if (mask & bit_of[k]) {
			NRF_SAADC->CH[ch].CONFIG = CH_CONFIG;
			NRF_SAADC->CH[ch].PSELN = 0;
			NRF_SAADC->CH[ch].PSELP = PSELP(ain_of[k]);
			ch++;
		}
	}
	NRF_SAADC->ENABLE = 1;
	NRF_SAADC->EVENTS_CALIBRATEDONE = 0;
	NRF_SAADC->TASKS_CALIBRATEOFFSET = 1;
	if (!wait_evt(&NRF_SAADC->EVENTS_CALIBRATEDONE, 20000U)) {
		saadc_off();
		return -ETIMEDOUT;
	}
	NRF_SAADC->EVENTS_CALIBRATEDONE = 0;
	return 0;
}

/* Una conversión de todos los canales habilitados. */
static int saadc_sample(unsigned nch)
{
	NRF_SAADC->RESULT.PTR = (uint32_t)result;
	NRF_SAADC->RESULT.MAXCNT = nch;
	NRF_SAADC->EVENTS_STARTED = 0;
	NRF_SAADC->EVENTS_END = 0;
	NRF_SAADC->TASKS_START = 1;
	if (!wait_evt(&NRF_SAADC->EVENTS_STARTED, 200U)) {
		return -ETIMEDOUT;
	}
	NRF_SAADC->EVENTS_STARTED = 0;
	NRF_SAADC->TASKS_SAMPLE = 1;
	if (!wait_evt(&NRF_SAADC->EVENTS_END, CONV_MAX_US)) {
		NRF_SAADC->TASKS_STOP = 1;
		return -ETIMEDOUT;
	}
	NRF_SAADC->EVENTS_END = 0;
	return 0;
}

static inline uint16_t clamp_code(int16_t v)
{
	return (v < 0) ? 0U : (v >= (int16_t)BANCO_SEN_CODES) ? (uint16_t)(BANCO_SEN_CODES - 1U) : (uint16_t)v;
}

static bool leadoff_now(void)
{
	const int a = gpio_is_ready_dt(&lo_mas) ? gpio_pin_get_dt(&lo_mas) : 0;
	const int b = gpio_is_ready_dt(&lo_menos) ? gpio_pin_get_dt(&lo_menos) : 0;

	return (a == 1) || (b == 1);
}

static void msg_reset(uint32_t t_ms)
{
	banco_wr_init(&mw, msg, sizeof(msg));
	banco_stream_begin(&mw, msg_seq, t_ms, cur_fs, cur_mask, per_msg);
	msg_n = 0U;
}

static void sen_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		(void)k_sem_take(&tick_sem, K_FOREVER);
		k_mutex_lock(&sen_lock, K_FOREVER);
		if (!run) {
			k_mutex_unlock(&sen_lock);
			continue;
		}
		const uint32_t now = k_uptime_get_32();

		if (fresh) {
			fresh = false;
			msg_reset(now);
		}
		if (saadc_sample(cur_nch) != 0) {
			atomic_set(&adc_err, 1);
			k_mutex_unlock(&sen_lock);
			continue;
		}

		uint16_t v[3] = { 0, 0, 0 };
		unsigned ch = 0;
		const bool lo = leadoff_now();

		for (unsigned k = 0; k < 3U; k++) {
			if (cur_mask & bit_of[k]) {
				v[k] = clamp_code(result[ch++]);
				acc_sum[k] += v[k];
				if (v[k] >= SAT_HI_CODE || v[k] <= SAT_LO_CODE) {
					acc_sat = true;
				}
			}
		}

		/* Anillo */
		const uint32_t h = (uint32_t)atomic_get(&ring_head);
		const uint32_t slot = h % BANCO_SEN_RING;

		ring[0][slot] = v[0];
		ring[1][slot] = v[1];
		ring[2][slot] = v[2];
		if (lo) {
			ring_lo[slot / 8U] |= (uint8_t)BIT(slot % 8U);
		} else {
			ring_lo[slot / 8U] &= (uint8_t)~BIT(slot % 8U);
		}
		atomic_set(&ring_head, (atomic_val_t)(h + 1U));

		/* Medias cada medio segundo */
		if (++acc_n >= MAX(1U, cur_fs / 2U)) {
			atomic_val_t valid = 0;

			for (unsigned k = 0; k < 3U; k++) {
				if (cur_mask & bit_of[k]) {
					const float mv = ((float)acc_sum[k] / (float)acc_n) * BANCO_SEN_FULL_MV / BANCO_SEN_CODES;

					atomic_set(&avg_mv[k], (atomic_val_t)(mv + 0.5f));
					valid |= bit_of[k];
				}
				acc_sum[k] = 0U;
			}
			atomic_set(&avg_valid, valid);
			atomic_set(&sat_flag, acc_sat ? 1 : 0);
			acc_sat = false;
			acc_n = 0U;
		}

		/* ECG: cadena y detector de producción */
		uint16_t ecg_f = (uint16_t)ECG_TELEMETRY_OFFSET_CODE;
		uint8_t ecg_r = 0U;

		if (ecg_on) {
			(void)banco_ecg_sample(v[0], lo, &ecg_f, &ecg_r);
		}

		/* STREAM: canales en el orden de sus bits */
		for (unsigned k = 0; k < 3U; k++) {
			if (cur_mask & bit_of[k]) {
				banco_put_u16(&mw, v[k]);
			}
		}
		if (cur_mask & BANCO_SEN_ECGF) {
			banco_put_u16(&mw, ecg_f);
		}
		if (cur_mask & BANCO_SEN_ECGR) {
			banco_put_u16(&mw, ecg_r);
		}
		if (++msg_n >= per_msg) {
			if (banco_ble_connected()) {
				/* Las señales dejan siempre 2 permisos libres: respuestas, estado y log no quedan esperando. */
				if (banco_ble_free() < 3U ||
				    banco_ble_send(BANCO_CH_STREAM, msg, (uint16_t)mw.n, K_NO_WAIT) != 0) {
					atomic_inc(&dropped);
				}
			}
			msg_seq++;
			msg_reset(now + (uint32_t)(1000U / cur_fs));
		}
		k_mutex_unlock(&sen_lock);
	}
}

void banco_sen_init(void)
{
	if (gpio_is_ready_dt(&lo_mas)) {
		(void)gpio_pin_configure_dt(&lo_mas, GPIO_INPUT);
	}
	if (gpio_is_ready_dt(&lo_menos)) {
		(void)gpio_pin_configure_dt(&lo_menos, GPIO_INPUT);
	}
	saadc_off();
	k_timer_init(&tick_timer, tick_fn, NULL);
	k_thread_create(&sen_tid, sen_stack, SEN_STACK_SIZE, sen_thread, NULL, NULL, NULL, SEN_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&sen_tid, "banco_sen");
}

int banco_sen_start(uint16_t fs, uint8_t mask)
{
	if (fs < BANCO_SEN_FS_MIN || fs > BANCO_SEN_FS_MAX || (mask & BANCO_SEN_HW_MASK) == 0U ||
	    (mask & ~BANCO_SEN_MASK_ALL) != 0U) {
		return -EINVAL;
	}
	if ((mask & (BANCO_SEN_ECGF | BANCO_SEN_ECGR)) != 0U &&
	    (!(mask & BANCO_SEN_ECG) || fs != BANCO_SEN_ECG_FS)) {
		return -EINVAL;   /* los canales calculados necesitan el ECG a 250 Hz */
	}
	k_timer_stop(&tick_timer);
	k_mutex_lock(&sen_lock, K_FOREVER);
	run = false;
	const int rc = saadc_setup(mask & BANCO_SEN_HW_MASK);

	if (rc == 0) {
		cur_fs = fs;
		cur_mask = mask;
		cur_nch = (uint8_t)banco_sen_nch(mask & BANCO_SEN_HW_MASK);
		ecg_on = (mask & BANCO_SEN_ECG) && fs == BANCO_SEN_ECG_FS;
		banco_ecg_reset(ecg_on);
		per_msg = banco_sen_per_msg(fs, mask);
		memset(acc_sum, 0, sizeof(acc_sum));
		acc_n = 0U;
		acc_sat = false;
		atomic_set(&avg_valid, 0);
		atomic_set(&adc_err, 0);
		fresh = true;
		run = true;
	}
	k_mutex_unlock(&sen_lock);
	if (rc != 0) {
		LOG_ERR("SAADC: la calibración no terminó (rc=%d)", rc);
		return rc;
	}
	k_timer_start(&tick_timer, K_USEC(1000000U / fs), K_USEC(1000000U / fs));
	LOG_INF("Señales: %u Hz, canales%s%s%s%s%s, %u muestras por mensaje", fs, (mask & BANCO_SEN_ECG) ? " ECG" : "",
		(mask & BANCO_SEN_PDC) ? " presión-DC" : "", (mask & BANCO_SEN_PAC) ? " presión-AC" : "",
		(mask & BANCO_SEN_ECGF) ? " ECG-filtrado" : "", (mask & BANCO_SEN_ECGR) ? " marcas-R" : "", per_msg);
	if ((mask & BANCO_SEN_ECG) && fs == BANCO_SEN_ECG_FS) {
		LOG_INF("ECG: análisis de producción activo (2 s de aprendizaje)");
	} else if (mask & BANCO_SEN_ECG) {
		LOG_INF("ECG: sin análisis (solo corre a 250 Hz)");
	}
	return 0;
}

void banco_sen_stop(void)
{
	k_timer_stop(&tick_timer);
	k_mutex_lock(&sen_lock, K_FOREVER);
	const bool was = run;

	run = false;
	saadc_off();
	ecg_on = false;
	banco_ecg_reset(false);
	atomic_set(&avg_valid, 0);
	k_mutex_unlock(&sen_lock);
	if (was) {
		LOG_INF("Señales detenidas");
	}
}

bool banco_sen_running(void)
{
	return run;
}

uint16_t banco_sen_fs(void)
{
	return run ? cur_fs : 0U;
}

uint8_t banco_sen_mask(void)
{
	return run ? cur_mask : 0U;
}

uint8_t banco_sen_per_msg_now(void)
{
	return run ? per_msg : 0U;
}

float banco_sen_pdc_mv(void)
{
	if (!(atomic_get(&avg_valid) & BANCO_SEN_PDC)) {
		return NAN;
	}
	return (float)atomic_get(&avg_mv[1]);
}

uint32_t banco_sen_head(void)
{
	return (uint32_t)atomic_get(&ring_head);
}

bool banco_sen_get(uint32_t idx, uint16_t *ecg, uint16_t *pdc, uint16_t *pac, bool *leadoff)
{
	const uint32_t h = banco_sen_head();

	if (idx >= h || h - idx > BANCO_SEN_RING - 16U) {
		return false;   /* futura, o ya pisada (con margen para la escritura en curso) */
	}
	const uint32_t s = idx % BANCO_SEN_RING;

	*ecg = ring[0][s];
	*pdc = ring[1][s];
	*pac = ring[2][s];
	*leadoff = (ring_lo[s / 8U] & BIT(s % 8U)) != 0U;
	return true;
}

void banco_sen_status(banco_wr_t *w)
{
	banco_sen_t s = { 0 };
	const atomic_val_t valid = atomic_get(&avg_valid);
	const int a = gpio_is_ready_dt(&lo_mas) ? gpio_pin_get_dt(&lo_mas) : 0;
	const int b = gpio_is_ready_dt(&lo_menos) ? gpio_pin_get_dt(&lo_menos) : 0;

	s.corriendo = run ? 1U : 0U;
	s.fs = banco_sen_fs();
	s.mask = banco_sen_mask();
	s.lo_mas = (a == 1) ? 1U : 0U;
	s.lo_menos = (b == 1) ? 1U : 0U;
	s.perdidos = (uint16_t)MIN((uint32_t)atomic_get(&dropped), 0xFFFFU);
	s.ecg_mv = (valid & BANCO_SEN_ECG) ? (uint16_t)atomic_get(&avg_mv[0]) : 0U;
	s.pdc_mv = (valid & BANCO_SEN_PDC) ? (uint16_t)atomic_get(&avg_mv[1]) : 0U;
	s.pac_mv = (valid & BANCO_SEN_PAC) ? (uint16_t)atomic_get(&avg_mv[2]) : 0U;
	if (valid & BANCO_SEN_PDC) {
		const float slope = banco_param_get(BANCO_P_PRS_MV_MMHG);
		const float mmhg = ((float)s.pdc_mv - banco_param_get(BANCO_P_PRS_CERO_MV)) / slope;

		s.mmhg_x10 = (int16_t)CLAMP(mmhg * 10.0f, -32767.0f, 32767.0f);
	}
	if (s.corriendo && atomic_get(&sat_flag)) {
		s.ind |= BANCO_IND_SEN_SAT;
	}
	if (atomic_get(&adc_err)) {
		s.ind |= BANCO_IND_SEN_ADC_ERR;
	}
	if (s.lo_mas || s.lo_menos) {
		s.ind |= BANCO_IND_SEN_LEADOFF;
	}
	s.estado = s.corriendo ? BANCO_EST_ENCENDIDA : BANCO_EST_APAGADA;
	banco_enc_sen(w, &s);
}
