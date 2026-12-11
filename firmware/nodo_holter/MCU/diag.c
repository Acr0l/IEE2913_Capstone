#include "diag.h"

#ifdef CONFIG_HOLTER_DIAG

#include "app_config.h"
#include "telemetry.h"
#include "rtc_time.h"
#include "state_machine.h"
#include "saadc_stream.h"
#include "storage_sd.h"
#include "watchdog.h"
#include "ble_gatt.h"

#include <zephyr/kernel.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_backend_std.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#if __has_include(<zephyr/net_buf.h>)
#include <zephyr/net_buf.h>
#else
#include <zephyr/net/buf.h>
#endif
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ============================================================================
 *  Arquitectura (el formato de cada línea está documentado en diag.h y en las líneas #COLS):
 *
 *    hilo de Análisis / BLE / máquina de estados --(ganchos, K_NO_WAIT)--+
 *                                                                        v
 *    hilo MUESTREADOR (prio PRIO_DIAG_SAMPLER_THREAD, 10 Hz) ------> txt_q / raw_q
 *                                                                        |
 *    hilo IMPRESOR (prio PRIO_DIAG_PRINT_THREAD) --------- printk --> USB CDC / UART
 *
 *  - Los ganchos solo copian datos a las colas (nunca tocan el puerto): un puerto lento no
 *    retrasa el análisis ni el BLE; las pérdidas, si ocurren, son de impresión y se cuentan
 *    (columnas drop_txt / drop_raw de la línea C).
 *  - El IMPRESOR es el único que llama a printk. Requiere CONFIG_LOG_PRINTK=n y
 *    CONFIG_LOG_BACKEND_UART=n (diag.conf): printk sale directo a la consola y nadie más escribe
 *    en el puerto; los LOG_* siguen saliendo por RTT.
 *  - Las líneas de texto se formatean en un único búfer estático protegido por un mutex (no en la
 *    pila del llamador, que puede ser la del hilo RX del BLE o la del hilo de Análisis).
 * ============================================================================ */

#define DIAG_VERSION        2
#define DIAG_LINE_MAX       320     /* mayor longitud (con '\0') de una línea de texto (#COLS ~290) */
#define DIAG_CHUNK          25      /* muestras por línea D/F (0.1 s a 250 Hz) */
#define DIAG_QTXT_DEPTH     32
#define DIAG_QRAW_DEPTH     48      /* 4.8 s de ECG pendiente de imprimir */
#define DIAG_TICK_MS        100     /* periodo del muestreador */
#define DIAG_SECOND_TICKS   10
#define DIAG_SLOW_TICKS     50      /* K, G y Q cada 5 s */
#define DIAG_HDR_TICKS      600     /* cabeceras #... cada 60 s */
#define DIAG_SAMPLER_STACK  3584
#define DIAG_PRINT_STACK    2560
#define DIAG_MAX_THREADS    24
#define DIAG_MAX_POOLS      12
#define DIAG_NTF_RING       16
#define DIAG_NTF_ERR_EVENTS 20      /* eventos "ble_ntf_err": los primeros N y luego 1 de cada 50 */

#ifdef CONFIG_BT_BUF_ACL_TX_COUNT
#define DIAG_ACL_TX_COUNT   CONFIG_BT_BUF_ACL_TX_COUNT
#else
#define DIAG_ACL_TX_COUNT   0   /* el controlador no expone este símbolo */
#endif

BUILD_ASSERT(DIAG_CHUNK <= 50 && (ECG_SAMPLE_RATE_HZ % DIAG_CHUNK) == 0,
	     "diag: DIAG_CHUNK debe dividir a la tasa de muestreo");
BUILD_ASSERT(DIAG_SECOND_TICKS * DIAG_TICK_MS == 1000, "diag: 1 s = DIAG_SECOND_TICKS ticks");

typedef struct {
	char s[DIAG_LINE_MAX];
} txt_msg_t;

typedef struct {
	uint32_t idx0;
	uint8_t  n;
	int16_t  raw[DIAG_CHUNK];
#ifdef CONFIG_HOLTER_DIAG_ECG_FILTERED
	int16_t  flt[DIAG_CHUNK];
#endif
} raw_msg_t;

K_MSGQ_DEFINE(txt_q, sizeof(txt_msg_t), DIAG_QTXT_DEPTH, 4);
K_MSGQ_DEFINE(raw_q, sizeof(raw_msg_t), DIAG_QRAW_DEPTH, 4);

K_THREAD_STACK_DEFINE(sampler_stack, DIAG_SAMPLER_STACK);
K_THREAD_STACK_DEFINE(print_stack, DIAG_PRINT_STACK);
static struct k_thread sampler_tid;
static struct k_thread print_tid;

static atomic_t drop_txt;       /* líneas de texto descartadas (cola llena / mutex ocupado) */
static atomic_t drop_raw;       /* bloques D/F descartados (cola llena) */
static atomic_t drop_log;       /* mensajes de LOG_* que el logger descartó antes de llegar aquí */
static atomic_t tx_bytes;       /* bytes enviados a printk (acumulado) */
static atomic_t hdr_req;        /* pide repetir las cabeceras en el próximo tick */
static bool     inited;
static char     reset_str[48];
static uint32_t reset_cause;

/* ---- Formateo de líneas de texto ------------------------------------------------------------ */
K_MUTEX_DEFINE(fmt_lock);
static txt_msg_t fmt_msg;

/* Encola fmt_msg (con fmt_lock tomado). */
static void post_locked(void)
{
	if (k_msgq_put(&txt_q, &fmt_msg, K_NO_WAIT) != 0) {
		atomic_inc(&drop_txt);
	}
}

static void put(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void put(const char *fmt, ...)
{
	va_list ap;

	if (k_mutex_lock(&fmt_lock, K_MSEC(5)) != 0) {
		atomic_inc(&drop_txt);
		return;
	}
	va_start(ap, fmt);
	(void)vsnprintf(fmt_msg.s, sizeof(fmt_msg.s), fmt, ap);
	va_end(ap);
	post_locked();
	k_mutex_unlock(&fmt_lock);
}

/* Variante BLOQUEANTE para el hilo muestreador (y el hilo del logger): formatea en un búfer local y
 * espera hasta 500 ms por lugar en la cola, de modo que una ráfaga (cabeceras, K, Q) no se pierda.
 * Solo se puede llamar desde hilos de baja prioridad que no sean el de Análisis ni el BLE. */
static void put_blk(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void put_blk(const char *fmt, ...)
{
	txt_msg_t m;
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(m.s, sizeof(m.s), fmt, ap);
	va_end(ap);
	if (k_msgq_put(&txt_q, &m, K_MSEC(500)) != 0) {
		atomic_inc(&drop_txt);
	}
}

void diag_event(const char *fmt, ...)
{
	va_list ap;

	if (k_mutex_lock(&fmt_lock, K_MSEC(5)) != 0) {
		atomic_inc(&drop_txt);
		return;
	}
	int n = snprintf(fmt_msg.s, sizeof(fmt_msg.s), "E,%u,", (unsigned)k_uptime_get_32());

	if (n > 0 && n < (int)sizeof(fmt_msg.s)) {
		va_start(ap, fmt);
		(void)vsnprintf(fmt_msg.s + n, sizeof(fmt_msg.s) - (size_t)n, fmt, ap);
		va_end(ap);
	}
	post_locked();
	k_mutex_unlock(&fmt_lock);
}

/* ============================================================================
 *  ECG
 * ============================================================================ */
K_MUTEX_DEFINE(ecg_lock);   /* hilo de Análisis <-> quien inicia/detiene la sesión */
static uint32_t ses_no;        /* sesiones de ECG iniciadas desde el arranque */
static bool     ses_active;
static int64_t  ses_t0_ms;     /* k_uptime al iniciar la sesión en curso */
static uint32_t sample_idx;    /* índice (global, desde el arranque) de la próxima muestra */
static uint32_t chunk_idx0;
static uint8_t  chunk_n;
static int16_t  chunk_raw[DIAG_CHUNK];
#ifdef CONFIG_HOLTER_DIAG_ECG_FILTERED
static int16_t  chunk_flt[DIAG_CHUNK];
#endif

/* Acumuladores del segundo en curso (línea S). */
static struct {
	uint16_t n;
	int16_t  rmin, rmax, fmin, fmax;
	int32_t  rsum;
	uint16_t sat, noise;
	float    g50_s1, g50_s2, g100_s1, g100_s2;   /* Goertzel de 50 y 100 Hz sobre el crudo */
} sec;

/* 2 cos(w) de Goertzel. La ventana es de ECG_SAMPLE_RATE_HZ muestras (1 s): 50 y 100 Hz caen en
 * bins enteros (ciclos completos), sin fuga del DC ni de la señal. */
static float g50_c, g100_c;

static void sec_reset(void)
{
	memset(&sec, 0, sizeof(sec));
	sec.rmin = INT16_MAX;
	sec.fmin = INT16_MAX;
	sec.rmax = INT16_MIN;
	sec.fmax = INT16_MIN;
}

static void flush_chunk(void)
{
	if (chunk_n == 0U) {
		return;
	}

	raw_msg_t m = {.idx0 = chunk_idx0, .n = chunk_n};

	memcpy(m.raw, chunk_raw, sizeof(int16_t) * chunk_n);
#ifdef CONFIG_HOLTER_DIAG_ECG_FILTERED
	memcpy(m.flt, chunk_flt, sizeof(int16_t) * chunk_n);
#endif
	if (k_msgq_put(&raw_q, &m, K_NO_WAIT) != 0) {
		atomic_inc(&drop_raw);
	}
	chunk_n = 0;
}

static void emit_ecg_second(void)
{
	const float p50 = sec.g50_s1 * sec.g50_s1 + sec.g50_s2 * sec.g50_s2 -
			  g50_c * sec.g50_s1 * sec.g50_s2;
	const float p100 = sec.g100_s1 * sec.g100_s1 + sec.g100_s2 * sec.g100_s2 -
			   g100_c * sec.g100_s1 * sec.g100_s2;
	const float n = (float)MAX(sec.n, 1U);
	/* Amplitud de la componente (códigos ADC) x10 */
	const int h50 = (int)(10.0f * 2.0f * sqrtf(fmaxf(p50, 0.0f)) / n + 0.5f);
	const int h100 = (int)(10.0f * 2.0f * sqrtf(fmaxf(p100, 0.0f)) / n + 0.5f);

	put("S,%u,%u,%d,%d,%d,%u,%u,%d,%d,%d,%d", (unsigned)k_uptime_get_32(),
	    (unsigned)sample_idx, (int)sec.rmin, (int)sec.rmax,
	    (int)(sec.rsum / (int32_t)MAX(sec.n, 1U)), (unsigned)sec.sat, (unsigned)sec.noise,
	    (int)sec.fmin, (int)sec.fmax, h50, h100);
	sec_reset();
}

void diag_ecg_session_start(void)
{
	k_mutex_lock(&ecg_lock, K_FOREVER);
	chunk_n = 0;
	sec_reset();
	ses_no++;
	ses_t0_ms = k_uptime_get();
	ses_active = true;
	diag_event("ses_start,%u,%u", (unsigned)ses_no, (unsigned)sample_idx);
	k_mutex_unlock(&ecg_lock);
	atomic_set(&hdr_req, 1);
}

void diag_ecg_session_stop(void)
{
	saadc_stream_stats_t st;

	saadc_stream_get_stats(&st);
	k_mutex_lock(&ecg_lock, K_FOREVER);
	flush_chunk();
	ses_active = false;
	diag_event("ses_stop,%u,%u,batches=%u,dropped=%u,overruns=%u", (unsigned)ses_no,
		   (unsigned)sample_idx, (unsigned)st.batches, (unsigned)st.dropped,
		   (unsigned)st.overruns);
	k_mutex_unlock(&ecg_lock);
}

void diag_ecg_sample(int16_t raw, float filtered, uint8_t flags)
{
	int32_t f = (int32_t)filtered;

	f = CLAMP(f, INT16_MIN, INT16_MAX);

	k_mutex_lock(&ecg_lock, K_FOREVER);
	if (chunk_n == 0U) {
		chunk_idx0 = sample_idx;
	}
	chunk_raw[chunk_n] = raw;
#ifdef CONFIG_HOLTER_DIAG_ECG_FILTERED
	chunk_flt[chunk_n] = (int16_t)f;
#endif
	chunk_n++;
	sample_idx++;

	sec.rmin = MIN(sec.rmin, raw);
	sec.rmax = MAX(sec.rmax, raw);
	sec.fmin = MIN(sec.fmin, (int16_t)f);
	sec.fmax = MAX(sec.fmax, (int16_t)f);
	sec.rsum += raw;
	{
		float s0 = (float)raw + g50_c * sec.g50_s1 - sec.g50_s2;

		sec.g50_s2 = sec.g50_s1;
		sec.g50_s1 = s0;
		s0 = (float)raw + g100_c * sec.g100_s1 - sec.g100_s2;
		sec.g100_s2 = sec.g100_s1;
		sec.g100_s1 = s0;
	}
	if (flags & DIAG_ECG_F_SAT) {
		sec.sat++;
	}
	if (flags & DIAG_ECG_F_NOISE) {
		sec.noise++;
	}

	if (chunk_n >= DIAG_CHUNK) {
		flush_chunk();
	}
	if (++sec.n >= ECG_SAMPLE_RATE_HZ) {
		emit_ecg_second();
	}
	k_mutex_unlock(&ecg_lock);
}

void diag_ecg_skip(uint32_t samples)
{
	k_mutex_lock(&ecg_lock, K_FOREVER);
	flush_chunk();
	sample_idx += samples;
	diag_event("gap,%u,%u", (unsigned)samples, (unsigned)sample_idx);
	k_mutex_unlock(&ecg_lock);
}

void diag_ecg_beat(uint32_t nr, uint16_t hr)
{
	put("B,%u,%u,%u,%u", (unsigned)k_uptime_get_32(), (unsigned)(sample_idx - 1U),
	    (unsigned)nr, (unsigned)hr);
}

void diag_ecg_prod(const diag_ecg_prod_t *p)
{
	put("P,%u,%u,%u,%u,%u,%d,%d,%d,%u,%u,%u,%u,%u,%u,%u", (unsigned)k_uptime_get_32(),
	    (unsigned)sample_idx, (unsigned)p->hr, (unsigned)p->electrode, (unsigned)p->learning,
	    (int)p->spk, (int)p->nrm_x100, (int)p->thr_x10, (unsigned)p->beats,
	    (unsigned)p->rr_reject, (unsigned)p->rng_reject, (unsigned)p->rr_count,
	    (unsigned)p->since, (unsigned)p->sat_run, (unsigned)p->noise_run);
}

/* ---- Tiempos del hilo de Análisis y del hilo BLE (ventana de 1 s; ciclos de DWT) ---------- */
static struct k_spinlock win_lock;
static struct {
	uint32_t nb;                 /* buffers procesados */
	uint32_t lat_sum, lat_max;   /* ISR del SAADC -> inicio del procesamiento */
	uint32_t p_sum, p_max;       /* duración del procesamiento de un buffer */
	uint32_t mtx_max;            /* espera máxima por g_telemetry_mutex al publicar */
	uint32_t lag_n, lag_sum, lag_max;   /* paquete listo -> hilo BLE despierto (Fast) */
	uint32_t rdy_n, rdy_sum, rdy_max;   /* paquete listo -> bt_gatt_notify retornó (Fast) */
} win;
static volatile uint32_t packet_ready_cyc;

void diag_ecg_batch(uint32_t isr_cyc, uint32_t start_cyc, uint32_t end_cyc)
{
	const uint32_t lat = start_cyc - isr_cyc;
	const uint32_t proc = end_cyc - start_cyc;
	k_spinlock_key_t key = k_spin_lock(&win_lock);

	win.nb++;
	win.lat_sum += lat;
	win.lat_max = MAX(win.lat_max, lat);
	win.p_sum += proc;
	win.p_max = MAX(win.p_max, proc);
	k_spin_unlock(&win_lock, key);
}

void diag_ecg_mutex_wait(uint32_t cycles)
{
	k_spinlock_key_t key = k_spin_lock(&win_lock);

	win.mtx_max = MAX(win.mtx_max, cycles);
	k_spin_unlock(&win_lock, key);
}

void diag_ecg_packet_ready(void)
{
	packet_ready_cyc = diag_cyc();
}

void diag_ble_fast_submit(void)
{
	const uint32_t lag = diag_cyc() - packet_ready_cyc;
	k_spinlock_key_t key = k_spin_lock(&win_lock);

	win.lag_n++;
	win.lag_sum += lag;
	win.lag_max = MAX(win.lag_max, lag);
	k_spin_unlock(&win_lock, key);
}

/* ============================================================================
 *  BLE: notificaciones y conexión
 * ============================================================================ */
static struct k_spinlock ntf_lock;
static struct {
	uint32_t t0;       /* k_cycle_get_32() al enviar */
} ring[DIAG_NTF_RING];
static uint8_t  ring_head, ring_len;
static uint32_t ntf_ok[DIAG_NTF_KINDS];
static uint32_t ntf_nosub, ntf_nomem, ntf_err, ntf_skip_mtu, ntf_cmp, ntf_orphan, ntf_ring_over;
static int      ntf_err_last;
static struct {                       /* ventana de 1 s */
	uint32_t cmp, cl_sum_us, cl_max_us, infl_max;
} xw;
static uint32_t conns, discs;
static uint8_t  last_reason;
static int64_t  conn_t0_ms = -1;
static int64_t  disc_t0_ms = -1;      /* instante de la última desconexión */
static int64_t  last_cmp_ms = -1;     /* última transmisión confirmada por el controlador */
static uint32_t reconn_ms;            /* duración de la última desconexión (hasta reconectar) */
static uint8_t  ccc_mask;

void diag_ble_ntf_result(diag_ntf_t kind, int rc, uint32_t t0_cyc)
{
	bool log_err = false;

	if (kind == DIAG_NTF_FAST) {
		const uint32_t rdy = diag_cyc() - packet_ready_cyc;
		k_spinlock_key_t wkey = k_spin_lock(&win_lock);

		win.rdy_n++;
		win.rdy_sum += rdy;
		win.rdy_max = MAX(win.rdy_max, rdy);
		k_spin_unlock(&win_lock, wkey);
	}

	k_spinlock_key_t key = k_spin_lock(&ntf_lock);

	if (rc == 0) {
		if (kind < DIAG_NTF_KINDS) {
			ntf_ok[kind]++;
		}
		if (ring_len >= DIAG_NTF_RING) {   /* se pierde la más antigua */
			ring_head = (uint8_t)((ring_head + 1U) % DIAG_NTF_RING);
			ring_len--;
			ntf_ring_over++;
		}
		ring[(ring_head + ring_len) % DIAG_NTF_RING].t0 = t0_cyc;
		ring_len++;
		xw.infl_max = MAX(xw.infl_max, (uint32_t)ring_len);
	} else if (rc == -EACCES) {
		ntf_nosub++;                       /* el central no está suscrito */
	} else {
		if (rc == -ENOMEM) {
			ntf_nomem++;
		}
		ntf_err++;
		ntf_err_last = rc;
		log_err = (ntf_err <= DIAG_NTF_ERR_EVENTS) || ((ntf_err % 50U) == 0U);
	}
	k_spin_unlock(&ntf_lock, key);

	if (log_err) {
		diag_event("ble_ntf_err,%u,%d", (unsigned)kind, rc);
	}
}

void diag_ble_ntf_done(void)
{
	const uint32_t now = k_cycle_get_32();
	k_spinlock_key_t key = k_spin_lock(&ntf_lock);

	if (ring_len == 0U) {
		ntf_orphan++;
	} else {
		const uint32_t t0 = ring[ring_head].t0;
		const uint32_t us = k_cyc_to_us_near32(now - t0);

		ring_head = (uint8_t)((ring_head + 1U) % DIAG_NTF_RING);
		ring_len--;
		ntf_cmp++;
		last_cmp_ms = k_uptime_get();
		xw.cmp++;
		xw.cl_sum_us += us;
		xw.cl_max_us = MAX(xw.cl_max_us, us);
	}
	k_spin_unlock(&ntf_lock, key);
}

void diag_ble_ntf_skip_mtu(void)
{
	k_spinlock_key_t key = k_spin_lock(&ntf_lock);

	ntf_skip_mtu++;
	k_spin_unlock(&ntf_lock, key);
}

void diag_ble_ccc(diag_ntf_t kind, uint16_t value)
{
	if (kind < DIAG_NTF_KINDS) {
		if (value != 0U) {
			ccc_mask |= (uint8_t)BIT(kind);
		} else {
			ccc_mask &= (uint8_t)~BIT(kind);
		}
	}
	diag_event("ble_ccc,%u,%u", (unsigned)kind, (unsigned)value);
}

void diag_ble_connected(void)
{
	k_spinlock_key_t key = k_spin_lock(&ntf_lock);

	ring_head = 0;
	ring_len = 0;
	k_spin_unlock(&ntf_lock, key);
	conns++;
	conn_t0_ms = k_uptime_get();
	if (disc_t0_ms >= 0) {
		reconn_ms = (uint32_t)(conn_t0_ms - disc_t0_ms);
	}
	diag_event("ble_conn,%u,reconn_ms=%u", (unsigned)conns, (unsigned)reconn_ms);
}

void diag_ble_disconnected(uint8_t reason)
{
	k_spinlock_key_t key = k_spin_lock(&ntf_lock);

	ring_head = 0;
	ring_len = 0;
	k_spin_unlock(&ntf_lock, key);
	discs++;
	last_reason = reason;
	conn_t0_ms = -1;
	disc_t0_ms = k_uptime_get();
	ccc_mask = 0;
	diag_event("ble_disc,%u,0x%02x", (unsigned)discs, (unsigned)reason);
}

/* ============================================================================
 *  Muestreador: líneas T, C, L, X, M (1 Hz), K, G, Q (cada 5 s) y cabeceras (cada 60 s)
 * ============================================================================ */
#define SRAM_TOTAL_BYTES   ((uint32_t)DT_REG_SIZE(DT_CHOSEN(zephyr_sram)))
#define FLASH_TOTAL_BYTES  ((uint32_t)DT_REG_SIZE(DT_CHOSEN(zephyr_flash)))

#ifdef CONFIG_HOLTER_DIAG_ISR_STACK
K_KERNEL_STACK_ARRAY_DECLARE(z_interrupt_stacks, CONFIG_MP_MAX_NUM_CPUS,
			     CONFIG_ISR_STACK_SIZE);

/* Bytes de la pila de interrupciones que nunca se usaron (relleno 0xAA de CONFIG_INIT_STACKS). */
static uint32_t isr_stack_free(uint32_t *size)
{
	const uint8_t *buf = K_KERNEL_STACK_BUFFER(z_interrupt_stacks[0]);
	const size_t sz = K_KERNEL_STACK_SIZEOF(z_interrupt_stacks[0]);
	size_t n = 0;

	while (n < sz && buf[n] == 0xAA) {
		n++;
	}
	*size = (uint32_t)sz;
	return (uint32_t)n;
}
#endif

/* ---- Hilos: pila y CPU ---- */
static struct {
	const struct k_thread *t;
	uint64_t prev_cyc;
} thr_tab[DIAG_MAX_THREADS];
static uint32_t thr_prev_cycle;
static struct {
	uint32_t up;
	uint32_t dt_cyc;
	uint32_t min_free;
	const char *min_name;
} kctx;
static uint32_t min_free_last = UINT32_MAX;
static char     min_free_name[24];

static void thread_cb(const struct k_thread *t, void *user_data)
{
	ARG_UNUSED(user_data);

	size_t unused = 0;
	uint32_t cpu_x10 = 0;
	const char *name = k_thread_name_get((k_tid_t)t);

	if (name == NULL || name[0] == '\0') {
		name = "?";
	}
	(void)k_thread_stack_space_get(t, &unused);

#ifdef CONFIG_THREAD_RUNTIME_STATS
	k_thread_runtime_stats_t rs;

	if (k_thread_runtime_stats_get((k_tid_t)t, &rs) == 0) {
		for (int i = 0; i < DIAG_MAX_THREADS; i++) {
			if (thr_tab[i].t == t) {
				if (kctx.dt_cyc != 0U) {
					cpu_x10 = (uint32_t)(((rs.execution_cycles -
							       thr_tab[i].prev_cyc) * 1000ULL) /
							     kctx.dt_cyc);
				}
				thr_tab[i].prev_cyc = rs.execution_cycles;
				break;
			}
			if (thr_tab[i].t == NULL) {   /* hilo nuevo: sin referencia previa */
				thr_tab[i].t = t;
				thr_tab[i].prev_cyc = rs.execution_cycles;
				break;
			}
		}
	}
#endif

	if ((uint32_t)unused < kctx.min_free) {
		kctx.min_free = (uint32_t)unused;
		kctx.min_name = name;
		strncpy(min_free_name, name, sizeof(min_free_name) - 1U);
		min_free_name[sizeof(min_free_name) - 1U] = '\0';
	}
	put_blk("K,%u,%s,%d,%u,%u,%u", (unsigned)kctx.up, name, (int)t->base.prio,
	    (unsigned)t->stack_info.size, (unsigned)unused, (unsigned)cpu_x10);
}

static void emit_threads(uint32_t up)
{
	const uint32_t now = k_cycle_get_32();

	kctx.up = up;
	kctx.dt_cyc = now - thr_prev_cycle;
	kctx.min_free = UINT32_MAX;
	kctx.min_name = NULL;
	thr_prev_cycle = now;
	k_thread_foreach_unlocked(thread_cb, NULL);
	min_free_last = kctx.min_free;
}

/* ---- Pools de buffers (BLE / net_buf): mínimo de disponibles muestreado a 10 Hz ---- */
#ifdef CONFIG_HOLTER_DIAG_BT_POOLS
static uint16_t pool_min[DIAG_MAX_POOLS];

static void pools_reset_min(void)
{
	for (int i = 0; i < DIAG_MAX_POOLS; i++) {
		pool_min[i] = UINT16_MAX;
	}
}

static void pools_sample(void)
{
	unsigned int i = 0;

	STRUCT_SECTION_FOREACH(net_buf_pool, pool) {
		if (i >= DIAG_MAX_POOLS) {
			break;
		}
		const uint16_t a = (uint16_t)atomic_get(&pool->avail_count);

		if (a < pool_min[i]) {
			pool_min[i] = a;
		}
		i++;
	}
}

static void emit_pools(uint32_t up)
{
	unsigned int i = 0;

	STRUCT_SECTION_FOREACH(net_buf_pool, pool) {
		if (i >= DIAG_MAX_POOLS) {
			break;
		}
		const unsigned int a = (unsigned int)atomic_get(&pool->avail_count);

		put_blk("Q,%u,%s,%u,%u,%u", (unsigned)up, pool->name ? pool->name : "?",
		    (unsigned)pool->buf_count, a, (unsigned)MIN(pool_min[i], (uint16_t)a));
		i++;
	}
	pools_reset_min();
}
#endif

static uint32_t qtxt_max, qraw_max;   /* picos de las colas propias en la ventana de 1 s */
static uint32_t qsd_max, qpkt_max;    /* picos de la cola hacia la SD y del semáforo de paquete ECG */

static void sample_fast(void)
{
	qtxt_max = MAX(qtxt_max, (uint32_t)k_msgq_num_used_get(&txt_q));
	qraw_max = MAX(qraw_max, (uint32_t)k_msgq_num_used_get(&raw_q));
	qpkt_max = MAX(qpkt_max, (uint32_t)k_sem_count_get(&g_ecg_packet_ready_sem));
#ifdef CONFIG_HOLTER_ENABLE_SD
	storage_stats_t sds;

	storage_get_stats(&sds);
	qsd_max = MAX(qsd_max, (uint32_t)sds.data_used);
#endif
#ifdef CONFIG_HOLTER_DIAG_BT_POOLS
	pools_sample();
#endif
}

/* ---- Heap del sistema (k_malloc) ---- */
#if defined(CONFIG_SYS_HEAP_RUNTIME_STATS) && (CONFIG_HEAP_MEM_POOL_SIZE > 0)
extern struct k_heap _system_heap;

static void heap_get(uint32_t *total, uint32_t *freeb, uint32_t *used, uint32_t *maxb)
{
	struct sys_memory_stats st;

	if (sys_heap_runtime_stats_get(&_system_heap.heap, &st) == 0) {
		*freeb = (uint32_t)st.free_bytes;
		*used = (uint32_t)st.allocated_bytes;
		*maxb = (uint32_t)st.max_allocated_bytes;
		*total = *freeb + *used;
	}
}
#else
static void heap_get(uint32_t *total, uint32_t *freeb, uint32_t *used, uint32_t *maxb)
{
	ARG_UNUSED(total);
	ARG_UNUSED(freeb);
	ARG_UNUSED(used);
	ARG_UNUSED(maxb);
}
#endif

/* ---- CPU de los dos hilos del propio diagnóstico (ventana de 1 s, décimas de %) ---- */
static uint32_t diag_cpu_x10(void)
{
#ifdef CONFIG_THREAD_RUNTIME_STATS
	static uint64_t prev_cyc;
	static uint32_t prev_now;
	k_thread_runtime_stats_t a, b;
	const uint32_t now = k_cycle_get_32();
	uint32_t x10 = 0;

	if (k_thread_runtime_stats_get(&sampler_tid, &a) == 0 &&
	    k_thread_runtime_stats_get(&print_tid, &b) == 0) {
		const uint64_t cur = a.execution_cycles + b.execution_cycles;

		if (prev_now != 0U && (now - prev_now) != 0U) {
			x10 = (uint32_t)(((cur - prev_cyc) * 1000ULL) / (uint64_t)(now - prev_now));
		}
		prev_cyc = cur;
		prev_now = now;
	}
	return x10;
#else
	return 0;
#endif
}

/* Margen del watchdog: INT32_MAX (no exigible / sin datos) se imprime como "na". */
static const char *mstr(char *buf, size_t n, int32_t v)
{
	if (v == INT32_MAX) {
		return "na";
	}
	(void)snprintf(buf, n, "%d", (int)v);
	return buf;
}

/* ---- Líneas #BOOT por hilo (nombre, prioridad, tamaño de pila) ---- */
static void boot_thread_cb(const struct k_thread *t, void *user_data)
{
	ARG_UNUSED(user_data);

	const char *name = k_thread_name_get((k_tid_t)t);

	put_blk("#BOOT,thread,%s,%d,%u", (name && name[0]) ? name : "?", (int)t->base.prio,
	    (unsigned)t->stack_info.size);
}

extern char _flash_used[] __attribute__((weak));   /* símbolo del linker (bytes de flash usados) */

static void emit_headers(void)
{
	uint32_t isr_size = 0;
	uint32_t isr_free = 0;
	uint32_t h_total = 0, h_free = 0, h_used = 0, h_max = 0;

#ifdef CONFIG_HOLTER_DIAG_ISR_STACK
	isr_free = isr_stack_free(&isr_size);
#endif
	heap_get(&h_total, &h_free, &h_used, &h_max);

	put_blk("#DIAG,v=%d,fs=%d,chunk=%d,tick_ms=%d,build=%s %s,filtered=%d", DIAG_VERSION,
	    ECG_SAMPLE_RATE_HZ, DIAG_CHUNK, DIAG_TICK_MS, __DATE__, __TIME__,
	    IS_ENABLED(CONFIG_HOLTER_DIAG_ECG_FILTERED) ? 1 : 0);
	put_blk("#CFG,adc_bits=%d,ovs_log2=%d,pkt_samples=%d,batch_deadline_us=%d,saadc_nbuf=%d,nibp=%d,sd=%d",
	    ADC_RESOLUTION_BITS, SAADC_OVERSAMPLE_LOG2, ECG_SAMPLES_PER_PACKET,
	    (int)((uint64_t)ECG_SAMPLES_PER_PACKET * 1000000ULL / ECG_SAMPLE_RATE_HZ), SAADC_NBUF,
	    IS_ENABLED(CONFIG_HOLTER_ENABLE_NIBP) ? 1 : 0, IS_ENABLED(CONFIG_HOLTER_ENABLE_SD) ? 1 : 0);
	put_blk("#BOOT,reset=0x%x(%s),sram_total=%u,ram_static=%u,flash_used=%u,flash_total=%u,isr_stack=%u,isr_free_at_hdr=%u,heap_total=%u",
	    (unsigned)reset_cause, reset_str, (unsigned)SRAM_TOTAL_BYTES,
	    (unsigned)((uintptr_t)_image_ram_end - (uintptr_t)_image_ram_start),
	    (unsigned)(uintptr_t)_flash_used, (unsigned)FLASH_TOTAL_BYTES, (unsigned)isr_size,
	    (unsigned)isr_free, (unsigned)h_total);
	put_blk("#BOOT,ble_req,intv_units=%d-%d,lat=%d,tout_units=%d,mtu_min_fast=%d,acl_tx_size=%d,acl_tx_count=%d,l2cap_tx_mtu=%d",
	    BLE_CONN_INTERVAL_MIN_UNITS, BLE_CONN_INTERVAL_MAX_UNITS, BLE_CONN_LATENCY,
	    BLE_CONN_TIMEOUT_UNITS, BLE_FAST_TEL_MIN_ATT_MTU, CONFIG_BT_BUF_ACL_TX_SIZE,
	    DIAG_ACL_TX_COUNT, CONFIG_BT_L2CAP_TX_MTU);
	put_blk("#BOOT,threads,name,prio,stack_bytes");
	k_thread_foreach_unlocked(boot_thread_cb, NULL);

	put_blk("#COLS,T,up_ms,ses,ses_ms,idx,state,unix,rtc_local,rtc_status");
	put_blk("#COLS,D,idx0,v0..v%d (codigo ADC crudo, %d por linea)", DIAG_CHUNK - 1, DIAG_CHUNK);
	put_blk("#COLS,F,idx0,v0..v%d (ECG filtrado, centrado en 0, retardo ~98 ms respecto de D)",
	    DIAG_CHUNK - 1);
	put_blk("#COLS,B,up_ms,idx,rr_samples,hr_bpm");
	put_blk("#COLS,S,up_ms,idx,rmin,rmax,rmean,sat,noise,fmin,fmax,h50_x10,h100_x10");
	put_blk("#COLS,P,up_ms,idx,hr,elec,learning,spk,nrmx100,thrx10,beats,rr_rej,rng_rej,rr_cnt,since,sat_run,noise_run");
	put_blk("#COLS,C,up_ms,nb,proc_avg_us,proc_max_us,lat_avg_us,lat_max_us,mtx_max_us,ble_rdy_avg_us,ble_rdy_max_us,buf_total,buf_dropped,overruns,saadc_hwto,wd_ana_ms,wd_nibp_ms,wd_sto_ms,wd_hw_ms,drop_txt,drop_raw,drop_log,qtxt_max,qraw_max,tx_bps,diag_cpu_x10");
	put_blk("#COLS,L,up_ms,conn,intv_x125,lat,tout_x10,mtu,phy_tx,phy_rx,dl_tx,dl_rx,rssi_dbm,conn_ms,conns,discs,last_reason,reconn_ms,down_ms,since_ack_ms,ccc,ecg_seq");
	put_blk("#COLS,X,up_ms,fast_ok,slow_ok,alm_ok,nosub,nomem,err,err_last,skip_mtu,cmp,cl_avg_us,cl_max_us,infl,infl_max,lag_avg_us,lag_max_us");
	put_blk("#COLS,M,up_ms,ram_total,ram_static,heap_total,heap_free,heap_used,heap_max,isr_size,isr_free,min_free,min_free_thread,q_adc,q_adc_pk,q_sd,q_sd_pk,pkt_pend,pkt_pend_pk");
	put_blk("#COLS,K,up_ms,thread,prio,stack,free_min,cpu_x10");
	put_blk("#COLS,Q,up_ms,pool,count,avail,avail_min");
	put_blk("#COLS,G,up_ms,state,session,ble,elec,hr,bat_pct,bat_mv,fault,alarms");
	put_blk("#COLS,E,up_ms,evento,...   (evento 'log' = LOG_* del firmware: nivel modulo: texto)");
	put_blk("#NOTE,F = D retrasada (taps-1)/2 muestras. idx = indice global de muestra (250 Hz) desde el arranque; un salto de idx entre lineas D = hueco (ver E,gap).");
	put_blk("#NOTE,rssi_dbm=-128: el controlador no lo entrega. cl_* = tiempo desde bt_gatt_notify hasta que el controlador confirma la transmision. ble_rdy_* = paquete ECG listo -> bt_gatt_notify retorna. drop_*>0: hubo perdidas de IMPRESION.");
	put_blk("#NOTE,cpu_x10 = CPU del hilo en la ventana de 5 s, en decimas de %%. diag_cpu_x10 = CPU de los 2 hilos del diagnostico en 1 s. ram_static = _image_ram_end - _image_ram_start (.data+.bss+noinit). min_free = menor pila libre entre todos los hilos.");
	put_blk("#NOTE,wd_*_ms = margen minimo del watchdog en la ventana (STALE o timeout menos el mayor intervalo entre latidos; negativo = habria reseteado; na = no exigible). proc_* se compara con batch_deadline_us. h50/h100 = amplitud en codigos ADC x10. q_adc_pk = pico desde inicio de sesion.");
}

static void emit_second(uint32_t up)
{
	/* ---- T: hora y anclas de tiempo ---- */
	rtc_datetime_t dt;

	rtc_time_get(&dt);
	put_blk("T,%u,%u,%u,%u,%d,%u,%04u-%02u-%02uT%02u:%02u:%02u,%u", (unsigned)up, (unsigned)ses_no,
	    (unsigned)(ses_active ? (uint32_t)(k_uptime_get() - ses_t0_ms) : 0U),
	    (unsigned)sample_idx, (int)state_machine_get(), (unsigned)rtc_time_now_unix(),
	    (unsigned)dt.year, (unsigned)dt.month, (unsigned)dt.day, (unsigned)dt.hour,
	    (unsigned)dt.minute, (unsigned)dt.second, (unsigned)rtc_time_status());

	/* ---- C: tiempos y cuellos de botella ---- */
	saadc_stream_stats_t st;
	static uint32_t tx_prev;
	uint32_t nb, p_avg, p_max, l_avg, l_max, mtx, rdy_n, rdy_sum, rdy_max;
	uint32_t lag_n, lag_sum, lag_max;
	k_spinlock_key_t key = k_spin_lock(&win_lock);

	nb = win.nb;
	p_avg = nb ? win.p_sum / nb : 0U;
	l_avg = nb ? win.lat_sum / nb : 0U;
	p_max = win.p_max;
	l_max = win.lat_max;
	mtx = win.mtx_max;
	lag_n = win.lag_n;
	lag_sum = win.lag_sum;
	lag_max = win.lag_max;
	rdy_n = win.rdy_n;
	rdy_sum = win.rdy_sum;
	rdy_max = win.rdy_max;
	memset(&win, 0, sizeof(win));
	k_spin_unlock(&win_lock, key);

	saadc_stream_get_stats(&st);
	const uint32_t tx_now = (uint32_t)atomic_get(&tx_bytes);
	char w0[12], w1[12], w2[12], w3[12];

	put_blk("C,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%s,%s,%s,%s,%u,%u,%u,%u,%u,%u,%u", (unsigned)up,
	    (unsigned)nb, (unsigned)(p_avg / DIAG_CYC_PER_US), (unsigned)(p_max / DIAG_CYC_PER_US),
	    (unsigned)(l_avg / DIAG_CYC_PER_US), (unsigned)(l_max / DIAG_CYC_PER_US),
	    (unsigned)(mtx / DIAG_CYC_PER_US),
	    (unsigned)(rdy_n ? (rdy_sum / rdy_n) / DIAG_CYC_PER_US : 0U),
	    (unsigned)(rdy_max / DIAG_CYC_PER_US),
	    (unsigned)st.batches, (unsigned)st.dropped, (unsigned)st.overruns,
	    (unsigned)st.hw_timeouts,
	    mstr(w0, sizeof(w0), watchdog_diag_take_min_margin_ms(WATCHDOG_CHECKPOINT_ANALYSIS)),
	    mstr(w1, sizeof(w1), watchdog_diag_take_min_margin_ms(WATCHDOG_CHECKPOINT_NIBP)),
	    mstr(w2, sizeof(w2), watchdog_diag_take_min_margin_ms(WATCHDOG_CHECKPOINT_STORAGE)),
	    mstr(w3, sizeof(w3), watchdog_diag_take_hw_margin_ms()),
	    (unsigned)atomic_get(&drop_txt), (unsigned)atomic_get(&drop_raw),
	    (unsigned)atomic_get(&drop_log), (unsigned)qtxt_max, (unsigned)qraw_max,
	    (unsigned)(tx_now - tx_prev), (unsigned)diag_cpu_x10());
	tx_prev = tx_now;
	qtxt_max = 0;
	qraw_max = 0;

	/* ---- L: enlace BLE ---- */
	diag_ble_link_t lk;

	(void)ble_gatt_diag_link(&lk);
	const int64_t now_ms = k_uptime_get();

	put_blk("L,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%u,%u,%u,%u,%d,%u,%u", (unsigned)up,
	    (unsigned)lk.connected, (unsigned)lk.interval, (unsigned)lk.latency,
	    (unsigned)lk.timeout, (unsigned)lk.mtu, (unsigned)lk.phy_tx, (unsigned)lk.phy_rx,
	    (unsigned)lk.dl_tx, (unsigned)lk.dl_rx, (int)lk.rssi,
	    (unsigned)(conn_t0_ms >= 0 ? (uint32_t)(now_ms - conn_t0_ms) : 0U),
	    (unsigned)conns, (unsigned)discs, (unsigned)last_reason, (unsigned)reconn_ms,
	    (unsigned)((conn_t0_ms < 0 && disc_t0_ms >= 0) ? (uint32_t)(now_ms - disc_t0_ms) : 0U),
	    (int)(last_cmp_ms >= 0 ? (int32_t)(now_ms - last_cmp_ms) : -1),
	    (unsigned)ccc_mask, (unsigned)g_telemetry.ecg_seq);

	/* ---- X: notificaciones ---- */
	uint32_t o[DIAG_NTF_KINDS], nosub, nomem, err, skip, cmp, infl, cl_n, cl_sum, cl_max, infl_max;
	int err_last;

	key = k_spin_lock(&ntf_lock);
	memcpy(o, ntf_ok, sizeof(o));
	nosub = ntf_nosub;
	nomem = ntf_nomem;
	err = ntf_err;
	err_last = ntf_err_last;
	skip = ntf_skip_mtu;
	cmp = ntf_cmp;
	infl = ring_len;
	cl_n = xw.cmp;
	cl_sum = xw.cl_sum_us;
	cl_max = xw.cl_max_us;
	infl_max = xw.infl_max;
	memset(&xw, 0, sizeof(xw));
	k_spin_unlock(&ntf_lock, key);

	put_blk("X,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%u,%u,%u,%u,%u,%u", (unsigned)up,
	    (unsigned)o[DIAG_NTF_FAST], (unsigned)o[DIAG_NTF_SLOW], (unsigned)o[DIAG_NTF_ALARM],
	    (unsigned)nosub, (unsigned)nomem, (unsigned)err, err_last, (unsigned)skip,
	    (unsigned)cmp, (unsigned)(cl_n ? cl_sum / cl_n : 0U), (unsigned)cl_max,
	    (unsigned)infl, (unsigned)infl_max,
	    (unsigned)(lag_n ? (lag_sum / lag_n) / DIAG_CYC_PER_US : 0U),
	    (unsigned)(lag_max / DIAG_CYC_PER_US));

	/* ---- M: memoria y colas de los módulos ---- */
	uint32_t isr_size = 0;
	uint32_t isr_free = 0;
	uint32_t h_total = 0, h_free = 0, h_used = 0, h_max = 0;

#ifdef CONFIG_HOLTER_DIAG_ISR_STACK
	isr_free = isr_stack_free(&isr_size);
#endif
	heap_get(&h_total, &h_free, &h_used, &h_max);
#ifdef CONFIG_HOLTER_ENABLE_SD
	storage_stats_t sd_st;

	storage_get_stats(&sd_st);
#endif
	put_blk("M,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%s,%u,%u,%u,%u,%u,%u", (unsigned)up,
	    (unsigned)SRAM_TOTAL_BYTES,
	    (unsigned)((uintptr_t)_image_ram_end - (uintptr_t)_image_ram_start),
	    (unsigned)h_total, (unsigned)h_free, (unsigned)h_used, (unsigned)h_max,
	    (unsigned)isr_size, (unsigned)isr_free,
	    (min_free_last == UINT32_MAX) ? -1 : (int)min_free_last,
	    min_free_name[0] ? min_free_name : "-",
	    (unsigned)st.q_used, (unsigned)st.q_peak,
#ifdef CONFIG_HOLTER_ENABLE_SD
	    (unsigned)sd_st.data_used,
#else
	    0U,
#endif
	    (unsigned)qsd_max, (unsigned)k_sem_count_get(&g_ecg_packet_ready_sem),
	    (unsigned)qpkt_max);
	qsd_max = 0;
	qpkt_max = 0;
}

static void emit_general(uint32_t up)
{
	char alarms[3 * MAX_ACTIVE_ALARMS + 1];
	system_state_t state;
	uint8_t flags[4];   /* session, ble, electrodes, battery % */
	uint16_t hr;
	int bat_mv;
	uint8_t fault;
	size_t pos = 0;

	if (k_mutex_lock(&g_telemetry_mutex, K_MSEC(20)) != 0) {
		return;
	}
	state = g_telemetry.state;
	flags[0] = g_telemetry.session_active;
	flags[1] = g_telemetry.ble_connected;
	flags[2] = g_telemetry.electrode_status;
	flags[3] = g_telemetry.battery_pct;
	hr = g_telemetry.heart_rate_bpm;
	bat_mv = (int)(g_telemetry.battery_voltage_v * 1000.0f);
	for (uint8_t i = 0; i < g_telemetry.active_alarm_count && pos + 3U < sizeof(alarms); i++) {
		pos += (size_t)snprintf(alarms + pos, sizeof(alarms) - pos, "%s%02x", i ? "|" : "",
					(unsigned)g_telemetry.active_alarms[i]);
	}
	k_mutex_unlock(&g_telemetry_mutex);
	fault = ble_gatt_fault_flags();
	if (pos == 0U) {
		alarms[0] = '-';
		alarms[1] = '\0';
	}

	put_blk("G,%u,%d,%u,%u,%u,%u,%u,%d,%u,%s", (unsigned)up, (int)state, (unsigned)flags[0],
	    (unsigned)flags[1], (unsigned)flags[2], (unsigned)hr, (unsigned)flags[3], bat_mv,
	    (unsigned)fault, alarms);
}

static void sampler_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	int64_t next = k_uptime_get();
	uint32_t tick = 0;

	thr_prev_cycle = k_cycle_get_32();
#ifdef CONFIG_HOLTER_DIAG_BT_POOLS
	pools_reset_min();
#endif
	emit_headers();

	for (;;) {
		next += DIAG_TICK_MS;
		if (next < k_uptime_get() - 1000) {
			next = k_uptime_get();   /* se atrasó mucho: no recuperar a ráfagas */
		}
		k_sleep(K_TIMEOUT_ABS_MS(next));
		tick++;

		sample_fast();
		if (atomic_cas(&hdr_req, 1, 0)) {
			emit_headers();
		}
		if ((tick % DIAG_SECOND_TICKS) == 0U) {
			emit_second(k_uptime_get_32());
		}
		if ((tick % DIAG_SLOW_TICKS) == 0U) {
			const uint32_t up = k_uptime_get_32();

			emit_threads(up);
			emit_general(up);
#ifdef CONFIG_HOLTER_DIAG_BT_POOLS
			emit_pools(up);
#endif
		}
		if ((tick % DIAG_HDR_TICKS) == 0U) {
			emit_headers();
		}
	}
}

/* ============================================================================
 *  Impresor: único que llama a printk
 * ============================================================================ */
static void print_values(char tag, uint32_t idx0, const int16_t *v, uint8_t n)
{
	char line[DIAG_CHUNK * 7 + 24];
	int pos = snprintf(line, sizeof(line), "%c,%u", tag, (unsigned)idx0);

	for (uint8_t i = 0; i < n && pos < (int)sizeof(line) - 8; i++) {
		pos += snprintf(line + pos, sizeof(line) - (size_t)pos, ",%d", (int)v[i]);
	}
	printk("%s\n", line);
	atomic_add(&tx_bytes, pos + 1);
}

static void print_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	txt_msg_t t;
	raw_msg_t r;

	for (;;) {
		bool did = false;

		while (k_msgq_get(&txt_q, &t, K_NO_WAIT) == 0) {
			printk("%s\n", t.s);
			atomic_add(&tx_bytes, (atomic_val_t)strlen(t.s) + 1);
			did = true;
		}
		if (k_msgq_get(&raw_q, &r, did ? K_NO_WAIT : K_MSEC(5)) == 0) {
			print_values('D', r.idx0, r.raw, r.n);
#ifdef CONFIG_HOLTER_DIAG_ECG_FILTERED
			print_values('F', r.idx0, r.flt, r.n);
#endif
		}
	}
}

/* ============================================================================
 *  Backend de log: TODO LOG_* del firmware viaja por el mismo camino que D (línea "E,up_ms,log,...")
 *  En diag.conf el backend UART del logger está desactivado (un solo escritor en el COM); RTT sigue.
 * ============================================================================ */
#if defined(CONFIG_LOG) && defined(CONFIG_LOG_OUTPUT)
static char   log_line[DIAG_LINE_MAX - 32];
static size_t log_len;
static bool   log_panic_mode;

static void log_flush_line(void)
{
	if (log_len == 0U) {
		return;
	}
	log_line[log_len] = '\0';

	txt_msg_t m;
	const int n = snprintf(m.s, sizeof(m.s), "E,%u,log,%s", (unsigned)k_uptime_get_32(), log_line);

	(void)n;
	if (k_msgq_put(&txt_q, &m, K_MSEC(200)) != 0) {
		atomic_inc(&drop_txt);
	}
	log_len = 0;
}

static int log_out_cb(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);

	for (size_t i = 0; i < length; i++) {
		const char c = (char)data[i];

		if (c == '\r') {
			continue;
		}
		if (c == '\n') {
			log_flush_line();
			continue;
		}
		if (log_len < sizeof(log_line) - 1U) {
			log_line[log_len++] = c;
		}
	}
	return (int)length;
}

static uint8_t log_out_buf[96];
LOG_OUTPUT_DEFINE(diag_log_output, log_out_cb, log_out_buf, sizeof(log_out_buf));

static void log_be_init(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static void log_be_process(const struct log_backend *const backend, union log_msg_generic *msg)
{
	ARG_UNUSED(backend);

	if (log_panic_mode) {
		return;
	}
	/* Sin marca de tiempo ni colores: el tiempo lo da up_ms de la línea E. */
	log_format_func_t fn = log_format_func_t_get(LOG_OUTPUT_TEXT);

	fn(&diag_log_output, &msg->log, LOG_OUTPUT_FLAG_LEVEL);
	log_output_flush(&diag_log_output);
}

static void log_be_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
	log_panic_mode = true;   /* los hilos del diagnóstico ya no corren: no se emite más */
}

static void log_be_dropped(const struct log_backend *const backend, uint32_t cnt)
{
	ARG_UNUSED(backend);
	atomic_add(&drop_log, (atomic_val_t)cnt);
}

static const struct log_backend_api diag_log_api = {
	.process = log_be_process,
	.panic = log_be_panic,
	.init = log_be_init,
	.dropped = log_be_dropped,
};

LOG_BACKEND_DEFINE(diag_log_backend, diag_log_api, true);
#endif /* CONFIG_LOG && CONFIG_LOG_OUTPUT */

/* ============================================================================
 *  Arranque
 * ============================================================================ */
static void reset_cause_string(uint32_t c)
{
	static const struct {
		uint32_t flag;
		const char *name;
	} causes[] = {
		{RESET_PIN, "PIN"}, {RESET_SOFTWARE, "SW"}, {RESET_BROWNOUT, "BOR"},
		{RESET_POR, "POR"}, {RESET_WATCHDOG, "WDT"}, {RESET_DEBUG, "DBG"},
		{RESET_CPU_LOCKUP, "LOCKUP"},
	};
	size_t pos = 0;

	reset_str[0] = '\0';
	for (size_t i = 0; i < ARRAY_SIZE(causes); i++) {
		if (c & causes[i].flag) {
			pos += (size_t)snprintf(reset_str + pos, sizeof(reset_str) - pos, "%s%s",
						pos ? "|" : "", causes[i].name);
		}
	}
	if (pos == 0U) {
		strcpy(reset_str, "-");
	}
}

void diag_init(void)
{
	if (inited) {
		return;
	}

	/* Contador de ciclos de CPU para medir tiempos con resolución de 15.6 ns. */
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

	reset_cause = 0;
	if (hwinfo_get_reset_cause(&reset_cause) != 0) {
		reset_cause = 0;
	}
	reset_cause_string(reset_cause);
	g50_c = 2.0f * cosf(2.0f * 3.14159265f * 50.0f / (float)ECG_SAMPLE_RATE_HZ);
	g100_c = 2.0f * cosf(2.0f * 3.14159265f * 100.0f / (float)ECG_SAMPLE_RATE_HZ);
	sec_reset();

	k_thread_create(&sampler_tid, sampler_stack, DIAG_SAMPLER_STACK, sampler_thread, NULL, NULL,
			NULL, PRIO_DIAG_SAMPLER_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&sampler_tid, "diag_sampler");
	k_thread_create(&print_tid, print_stack, DIAG_PRINT_STACK, print_thread, NULL, NULL, NULL,
			PRIO_DIAG_PRINT_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&print_tid, "diag_print");
	inited = true;
}

#endif /* CONFIG_HOLTER_DIAG */
