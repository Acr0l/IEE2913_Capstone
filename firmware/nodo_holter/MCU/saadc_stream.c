#include "saadc_stream.h"
#include "app_config.h"
#include "diag.h"

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/nrf_clock_control.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <errno.h>
#include <string.h>

#include <nrfx.h>
#include <helpers/nrfx_gppi.h>   /* nrfx >= 4.0 (NCS 3.4): reemplaza a nrfx_ppi */

LOG_MODULE_REGISTER(saadc_stream, LOG_LEVEL_INF);

/* ============================================================================
 *  Acceso directo a registros (MDK de Nordic): no se usa nrfx_saadc ni el
 *  subsistema ADC de Zephyr. Los valores numéricos de los campos salen de la
 *  Product Specification del nRF52840 (capítulos SAADC, TIMER y PPI) y se
 *  nombran abajo para que el código se lea sin abrir el datasheet.
 * ============================================================================ */
#define SAADC_TIMER            NRF_TIMER3   /* TIMER0 = radio BLE de Zephyr; TIMER3 queda libre */

/* SAADC.INTEN/INTENSET/INTENCLR */
#define INT_STARTED            BIT(0)
#define INT_END                BIT(1)

/* SAADC.CH[n].CONFIG */
#define CH_CFG_RESP_BYPASS     (0U << 0)    /* sin resistencia en la entrada positiva */
#define CH_CFG_RESN_BYPASS     (0U << 4)
#define CH_CFG_GAIN_1_6        (0U << 8)    /* ganancia 1/6 -> rango 0..3.6 V con ref. interna */
#define CH_CFG_REF_INTERNAL    (0U << 12)   /* referencia interna 0.6 V */
#define CH_CFG_MODE_SE         (0U << 20)   /* single-ended */
#define CH_CFG_BURST_ON        (1U << 24)   /* Burst: un SAMPLE dispara las 2^N conversiones */

#if   SAADC_ACQ_TIME_US == 3
#define CH_TACQ_CODE 0U
#elif SAADC_ACQ_TIME_US == 5
#define CH_TACQ_CODE 1U
#elif SAADC_ACQ_TIME_US == 10
#define CH_TACQ_CODE 2U
#elif SAADC_ACQ_TIME_US == 15
#define CH_TACQ_CODE 3U
#elif SAADC_ACQ_TIME_US == 20
#define CH_TACQ_CODE 4U
#elif SAADC_ACQ_TIME_US == 40
#define CH_TACQ_CODE 5U
#else
#error "SAADC_ACQ_TIME_US debe ser 3, 5, 10, 15, 20 o 40"
#endif

#define CH_CONFIG_VALUE  (CH_CFG_RESP_BYPASS | CH_CFG_RESN_BYPASS | CH_CFG_GAIN_1_6 |     \
			  CH_CFG_REF_INTERNAL | (CH_TACQ_CODE << 16) | CH_CFG_MODE_SE |    \
			  CH_CFG_BURST_ON)

/* SAADC.CH[n].PSELP: 0 = no conectado, 1..8 = AIN0..AIN7 */
#define PSELP_AIN(ain)         ((uint32_t)(ain) + 1U)
#define PSELP_NC               0U

/* SAADC.RESOLUTION: 0 = 8 bit, 1 = 10 bit, 2 = 12 bit, 3 = 14 bit */
#if   ADC_RESOLUTION_BITS == 8
#define RESOLUTION_CODE 0U
#elif ADC_RESOLUTION_BITS == 10
#define RESOLUTION_CODE 1U
#elif ADC_RESOLUTION_BITS == 12
#define RESOLUTION_CODE 2U
#elif ADC_RESOLUTION_BITS == 14
#define RESOLUTION_CODE 3U
#else
#error "ADC_RESOLUTION_BITS debe ser 8, 10, 12 o 14"
#endif

/* TIMER: base de 1 MHz (16 MHz / 2^4), COMPARE0 = periodo de muestreo. */
#define TIMER_PRESCALER        4U
#define TIMER_TICKS_PER_SAMPLE (1000000U / ECG_SAMPLE_RATE_HZ)

BUILD_ASSERT((1000000U % ECG_SAMPLE_RATE_HZ) == 0,
	     "ECG_SAMPLE_RATE_HZ debe dividir 1 MHz para tener un COMPARE exacto");
BUILD_ASSERT((ECG_SAMPLE_RATE_HZ % NIBP_SAMPLE_RATE_HZ) == 0,
	     "la decimación 250 Hz -> 50 Hz debe ser entera");

/* Presupuesto de tiempo con los 3 canales: 3 canales x 2^N conversiones x
 * (adquisición + ~2 us de conversión) debe ocupar menos de 3/4 del periodo de
 * muestreo, o un SAMPLE llegaría con el SAADC aún ocupado. Con los valores por
 * defecto: 3 x 16 x 42 us = 2.0 ms de 4 ms. */
#define CONV_US_ALL_CH  (3U * (1U << SAADC_OVERSAMPLE_LOG2) * (SAADC_ACQ_TIME_US + 2U))
BUILD_ASSERT(CONV_US_ALL_CH < (TIMER_TICKS_PER_SAMPLE * 3U) / 4U,
	     "SAADC no alcanza a convertir 3 canales en el periodo de muestreo");

/* ============================================================================
 *  Anillo de buffers EasyDMA
 * ============================================================================ */
#define NCH_ECG_ONLY   1U
#define NCH_WITH_NIBP  3U
#define WORDS_ECG      (SAADC_ECG_FRAMES_PER_BUF * NCH_ECG_ONLY)
#define WORDS_NIBP     (SAADC_NIBP_DECIMATION * NCH_WITH_NIBP)
#define BUF_WORDS      MAX(WORDS_ECG, WORDS_NIBP)

/* EasyDMA solo escribe en RAM de datos (no flash): los buffers son estáticos. */
static int16_t bufs[SAADC_NBUF][BUF_WORDS] __aligned(4);

/* Estado compartido ISR <-> hilos. Solo la ISR modifica fill/next/cur_*. */
static volatile uint8_t  fill_idx;      /* buffer que el hardware está llenando */
static volatile uint8_t  next_idx;      /* buffer cargado en RESULT.PTR (próximo START) */
static volatile uint8_t  cur_nch = NCH_ECG_ONLY;
static volatile uint8_t  cur_frames = SAADC_ECG_FRAMES_PER_BUF;
static volatile uint32_t done_seq;      /* buffers completados desde el arranque */
static volatile uint32_t frame_count;   /* tramas (250 Hz) de los buffers completados desde el arranque:
                                         * idx0 del próximo buffer que termine (plan §4.5, paso 8) */
static volatile bool     first_start;   /* el primer STARTED además arranca el TIMER */
static volatile bool     pending_nibp;  /* modo solicitado por saadc_stream_set_nibp() */
static volatile bool     running;

static saadc_stream_stats_t stats;

K_MSGQ_DEFINE(batch_q, sizeof(saadc_batch_t), 8, 4);
K_MSGQ_DEFINE(nibp_q, sizeof(saadc_nibp_sample_t), SAADC_NIBP_QUEUE_LEN, 2);
K_MUTEX_DEFINE(stream_lock);

static nrfx_gppi_handle_t ppi_sample;     /* TIMER.COMPARE0 -> SAADC.SAMPLE */
static nrfx_gppi_handle_t ppi_end_start;  /* SAADC.END      -> SAADC.START  */
static bool inited;
static bool hf_requested;

static const struct device *const clk_dev = DEVICE_DT_GET_ONE(nordic_nrf_clock);

static const uint8_t ch_ain[NCH_WITH_NIBP] = {
	SAADC_AIN_ECG, SAADC_AIN_NIBP_DC, SAADC_AIN_NIBP_AC,
};

#define HW_STEP_US     2U
#define HW_STOP_MAX_US 5000U    /* STOP puede esperar una conversión en curso (< 2.1 ms) */
#define HW_CAL_MAX_US  10000U   /* CALIBRATEOFFSET tarda ~1 ms */
#define HW_FAST_MAX_US 1000U    /* STOP/START con el SAADC ocioso: decenas de us */

/* Espera un evento del periférico. Seguro desde ISR (k_busy_wait). */
static bool wait_event(volatile uint32_t *ev, uint32_t max_us)
{
	for (uint32_t t = 0; t < max_us; t += HW_STEP_US) {
		if (*ev) {
			return true;
		}
		k_busy_wait(HW_STEP_US);
	}
	stats.hw_timeouts++;
	return false;
}

static inline void clear_event(volatile uint32_t *ev)
{
	*ev = 0;
	(void)*ev;   /* lectura de vuelta: evita reentrada espuria por escritura en buffer del bus */
}

static inline uint32_t words_for(uint8_t nch, uint8_t frames)
{
	return (uint32_t)nch * frames;
}

/* Habilita/deshabilita CH[1] (DC) y CH[2] (AC). CH[0] (ECG) siempre activo.
 * Solo se toca con el SAADC detenido (idle). */
static void set_channels(bool nibp)
{
	NRF_SAADC->CH[0].PSELP = PSELP_AIN(ch_ain[0]);
	NRF_SAADC->CH[1].PSELP = nibp ? PSELP_AIN(ch_ain[1]) : PSELP_NC;
	NRF_SAADC->CH[2].PSELP = nibp ? PSELP_AIN(ch_ain[2]) : PSELP_NC;
}

/* Carga en RESULT.PTR/MAXCNT el buffer del PRÓXIMO START. Los registros de
 * EasyDMA están doblemente bufereados: escribirlos después de STARTED no afecta
 * al buffer que se está llenando. */
static inline void load_next(void)
{
	next_idx = (uint8_t)((fill_idx + 1U) % SAADC_NBUF);
	NRF_SAADC->RESULT.PTR = (uint32_t)bufs[next_idx];
	NRF_SAADC->RESULT.MAXCNT = words_for(cur_nch, cur_frames);
}

static inline void timer_start_sampling(void)
{
	SAADC_TIMER->TASKS_CLEAR = 1;
	SAADC_TIMER->TASKS_START = 1;
	nrfx_gppi_conn_enable(ppi_sample);
}

/* Cambio de modo. Se llama desde la ISR justo después de STARTED de un buffer
 * nuevo: el buffer está vacío y el siguiente SAMPLE llega en >= 2 ms (por
 * presupuesto, ver CONV_US_ALL_CH), así que STOP + reconfiguración + START
 * (decenas de us) no pierde ninguna trama. */
static void apply_mode(bool nibp)
{
	nrfx_gppi_conn_disable(ppi_sample);
	nrfx_gppi_conn_disable(ppi_end_start);
	NRF_SAADC->INTENCLR = INT_STARTED | INT_END;

	clear_event(&NRF_SAADC->EVENTS_STOPPED);
	NRF_SAADC->TASKS_STOP = 1;
	(void)wait_event(&NRF_SAADC->EVENTS_STOPPED, HW_FAST_MAX_US);
	clear_event(&NRF_SAADC->EVENTS_STOPPED);

	set_channels(nibp);
	cur_nch = nibp ? NCH_WITH_NIBP : NCH_ECG_ONLY;
	cur_frames = nibp ? SAADC_NIBP_DECIMATION : SAADC_ECG_FRAMES_PER_BUF;

	/* Se reinicia el MISMO buffer (vacío) con la nueva geometría. */
	NRF_SAADC->RESULT.PTR = (uint32_t)bufs[fill_idx];
	NRF_SAADC->RESULT.MAXCNT = words_for(cur_nch, cur_frames);

	clear_event(&NRF_SAADC->EVENTS_STARTED);
	NRF_SAADC->TASKS_START = 1;
	(void)wait_event(&NRF_SAADC->EVENTS_STARTED, HW_FAST_MAX_US);

	/* Un STOP con buffer parcial puede haber generado END: no es un buffer válido. */
	clear_event(&NRF_SAADC->EVENTS_STARTED);
	clear_event(&NRF_SAADC->EVENTS_END);

	NRF_SAADC->INTENSET = INT_STARTED | INT_END;
	nrfx_gppi_conn_enable(ppi_sample);
	nrfx_gppi_conn_enable(ppi_end_start);
	stats.mode_switches++;
}

/* ============================================================================
 *  ISR del SAADC (nivel NVIC SAADC_IRQ_PRIO). Trabajo mínimo por buffer.
 * ============================================================================ */
static void on_end(void)
{
	/* El hardware terminó de llenar bufs[fill_idx]. El PPI END->START ya
	 * arrancó el siguiente (STARTED llega enseguida). */
	saadc_batch_t b = {
		.data = bufs[fill_idx],
		.seq = ++done_seq,
		.idx0 = frame_count,
		.nch = cur_nch,
		.frames = cur_frames,
#ifdef CONFIG_HOLTER_DIAG
		.isr_cyc = diag_cyc(),
#endif
	};

	/* Se avanza SIEMPRE, también si el buffer se descarta abajo: así el hueco queda como salto de idx0. */
	frame_count += cur_frames;

	stats.batches++;
	if (k_msgq_put(&batch_q, &b, K_NO_WAIT) != 0) {
		stats.dropped++;
	} else {
		const uint32_t used = k_msgq_num_used_get(&batch_q);

		if (used > stats.q_peak) {
			stats.q_peak = used;
		}
	}
}

static void on_started(void)
{
	if (first_start) {
		first_start = false;
		fill_idx = 0;
		timer_start_sampling();     /* recién ahora puede llegar un SAMPLE */
	} else {
		fill_idx = next_idx;        /* el buffer cargado antes es el que empezó */
	}

	if ((cur_nch == NCH_WITH_NIBP) != pending_nibp) {
		apply_mode(pending_nibp);
	}

	load_next();
}

static void saadc_isr(const void *arg)
{
	ARG_UNUSED(arg);

	/* Orden importa: primero END (usa fill_idx del buffer que terminó), luego
	 * STARTED (actualiza fill_idx al que empieza). */
	if (NRF_SAADC->EVENTS_END) {
		clear_event(&NRF_SAADC->EVENTS_END);
		on_end();
	}
	if (NRF_SAADC->EVENTS_STARTED) {
		clear_event(&NRF_SAADC->EVENTS_STARTED);
		on_started();
	}
}

/* ============================================================================
 *  Configuración de periféricos
 * ============================================================================ */
static void timer_configure(void)
{
	SAADC_TIMER->TASKS_STOP = 1;
	SAADC_TIMER->TASKS_CLEAR = 1;
	SAADC_TIMER->MODE = 0;                       /* modo temporizador */
	SAADC_TIMER->BITMODE = 0;                    /* 16 bits */
	SAADC_TIMER->PRESCALER = TIMER_PRESCALER;
	SAADC_TIMER->CC[0] = TIMER_TICKS_PER_SAMPLE;
	SAADC_TIMER->SHORTS = BIT(0);                /* COMPARE0 -> CLEAR: periodo fijo */
	SAADC_TIMER->EVENTS_COMPARE[0] = 0;
}

static void timer_shutdown(void)
{
	SAADC_TIMER->TASKS_STOP = 1;
	/* Errata TIMER "alto consumo con solo STOP": SHUTDOWN lo baja al mínimo. */
	SAADC_TIMER->TASKS_SHUTDOWN = 1;
}

static int saadc_configure(void)
{
	NRF_SAADC->ENABLE = 0;
	NRF_SAADC->RESOLUTION = RESOLUTION_CODE;
	NRF_SAADC->OVERSAMPLE = SAADC_OVERSAMPLE_LOG2;
	NRF_SAADC->SAMPLERATE = 0;                   /* modo Task: lo dispara el PPI, no el CC interno */

	for (int i = 0; i < (int)NCH_WITH_NIBP; i++) {
		NRF_SAADC->CH[i].PSELN = 0;
		NRF_SAADC->CH[i].CONFIG = CH_CONFIG_VALUE;
	}
	set_channels(false);

	NRF_SAADC->ENABLE = 1;

	clear_event(&NRF_SAADC->EVENTS_CALIBRATEDONE);
	NRF_SAADC->TASKS_CALIBRATEOFFSET = 1;
	if (!wait_event(&NRF_SAADC->EVENTS_CALIBRATEDONE, HW_CAL_MAX_US)) {
		NRF_SAADC->ENABLE = 0;
		return -ETIMEDOUT;
	}
	clear_event(&NRF_SAADC->EVENTS_CALIBRATEDONE);
	return 0;
}

/* ============================================================================
 *  API pública
 * ============================================================================ */
int saadc_stream_init(void)
{
	if (inited) {
		return 0;
	}
	if (!device_is_ready(clk_dev)) {
		LOG_ERR("clock_control (HFXO) no disponible");
		return -ENODEV;
	}

	/* nrfx_gppi_conn_alloc(evento, tarea, &handle): reserva un canal PPI libre (respetando los
	 * del controlador BLE) y lo conecta. Devuelve 0 si OK. Queda DESHABILITADO hasta conn_enable. */
	if (nrfx_gppi_conn_alloc((uint32_t)&SAADC_TIMER->EVENTS_COMPARE[0],
				 (uint32_t)&NRF_SAADC->TASKS_SAMPLE, &ppi_sample) != 0 ||
	    nrfx_gppi_conn_alloc((uint32_t)&NRF_SAADC->EVENTS_END,
				 (uint32_t)&NRF_SAADC->TASKS_START, &ppi_end_start) != 0) {
		LOG_ERR("sin canales PPI libres (CONFIG_NRFX_GPPI=y?)");
		return -ENOMEM;
	}

	IRQ_CONNECT(SAADC_IRQn, SAADC_IRQ_PRIO, saadc_isr, NULL, 0);

	inited = true;
	LOG_INF("SAADC por PPI+EasyDMA listo: TIMER3 %u Hz -> PPI -> SAMPLE, END -> PPI -> START, "
		"%dx%u buffers, sobremuestreo x%u, %d bits",
		ECG_SAMPLE_RATE_HZ, SAADC_NBUF,
		(unsigned)BUF_WORDS, 1U << SAADC_OVERSAMPLE_LOG2, ADC_RESOLUTION_BITS);
	return 0;
}

int saadc_stream_start(void)
{
	int rc = 0;

	k_mutex_lock(&stream_lock, K_FOREVER);

	if (running) {
		goto out;
	}
	if (!inited) {
		rc = -ENODEV;
		goto out;
	}

	/* El TIMER cuenta con HFCLK: sin HFXO usaría el oscilador RC interno (±1.5 %)
	 * y los 250 Hz derivarían. El controlador BLE solo pide HFXO durante sus
	 * eventos de radio, así que se pide explícitamente mientras se adquiere. */
	/* clock_control_on() devuelve >= 0 si la petición se aceptó (el controlador BLE ya puede tener el
	 * HFXO encendido: no es un error) y < 0 si falló; en ese caso rc queda en el log. */
	const int hf_rc = clock_control_on(clk_dev, CLOCK_CONTROL_NRF_SUBSYS_HF);

	if (hf_rc >= 0 || hf_rc == -EALREADY) {
		hf_requested = true;
	} else {
		/* Sin HFXO la FC y la frecuencia del notch de red quedan escaladas hasta ~1.5 %
		 * (el notch de 50 Hz, Q = 4, atenúa ~18 dB a 0.75 Hz de su centro en vez de >40 dB). */
		LOG_WRN("no se pudo pedir HFXO (rc=%d): la tasa de muestreo dependerá del RC interno", hf_rc);
	}

	rc = saadc_configure();
	if (rc != 0) {
		LOG_ERR("calibración del SAADC fallo rc=%d", rc);
		goto fail_clock;
	}
	timer_configure();

	memset(bufs, 0, sizeof(bufs));
	k_msgq_purge(&batch_q);
	k_msgq_purge(&nibp_q);
	memset(&stats, 0, sizeof(stats));

	fill_idx = 0;
	next_idx = 0;
	done_seq = 0;
	frame_count = 0;
	cur_nch = NCH_ECG_ONLY;
	cur_frames = SAADC_ECG_FRAMES_PER_BUF;
	pending_nibp = false;
	first_start = true;

	clear_event(&NRF_SAADC->EVENTS_STARTED);
	clear_event(&NRF_SAADC->EVENTS_END);
	clear_event(&NRF_SAADC->EVENTS_STOPPED);
	NVIC_ClearPendingIRQ(SAADC_IRQn);

	/* Buffer 0 para el primer START; el resto lo va cargando la ISR. */
	NRF_SAADC->RESULT.PTR = (uint32_t)bufs[0];
	NRF_SAADC->RESULT.MAXCNT = words_for(cur_nch, cur_frames);

	NRF_SAADC->INTENSET = INT_STARTED | INT_END;
	irq_enable(SAADC_IRQn);
	nrfx_gppi_conn_enable(ppi_end_start);

	running = true;
	NRF_SAADC->TASKS_START = 1;   /* STARTED (ISR) arranca el TIMER y habilita SAMPLE */

	LOG_INF("SAADC: adquisición iniciada (solo ECG, %u tramas/buffer)",
		(unsigned)SAADC_ECG_FRAMES_PER_BUF);
	goto out;

fail_clock:
	if (hf_requested) {
		(void)clock_control_off(clk_dev, CLOCK_CONTROL_NRF_SUBSYS_HF);
		hf_requested = false;
	}
out:
	k_mutex_unlock(&stream_lock);
	return rc;
}

void saadc_stream_stop(void)
{
	k_mutex_lock(&stream_lock, K_FOREVER);

	if (!running) {
		goto out;
	}

	irq_disable(SAADC_IRQn);
	nrfx_gppi_conn_disable(ppi_sample);
	nrfx_gppi_conn_disable(ppi_end_start);
	timer_shutdown();
	NRF_SAADC->INTENCLR = INT_STARTED | INT_END;

	clear_event(&NRF_SAADC->EVENTS_STOPPED);
	NRF_SAADC->TASKS_STOP = 1;
	(void)wait_event(&NRF_SAADC->EVENTS_STOPPED, HW_STOP_MAX_US);
	clear_event(&NRF_SAADC->EVENTS_STOPPED);
	NRF_SAADC->ENABLE = 0;

	clear_event(&NRF_SAADC->EVENTS_STARTED);
	clear_event(&NRF_SAADC->EVENTS_END);
	NVIC_ClearPendingIRQ(SAADC_IRQn);

	running = false;
	pending_nibp = false;
	cur_nch = NCH_ECG_ONLY;
	cur_frames = SAADC_ECG_FRAMES_PER_BUF;

	if (hf_requested) {
		(void)clock_control_off(clk_dev, CLOCK_CONTROL_NRF_SUBSYS_HF);
		hf_requested = false;
	}

	LOG_INF("SAADC: detenido (buffers=%u, descartados=%u, overruns=%u, cambios de modo=%u, "
		"timeouts HW=%u)", stats.batches, stats.dropped, stats.overruns,
		stats.mode_switches, stats.hw_timeouts);
out:
	k_mutex_unlock(&stream_lock);
}

bool saadc_stream_running(void)
{
	return running;
}

int saadc_stream_get_batch(saadc_batch_t *b, k_timeout_t timeout)
{
	return (k_msgq_get(&batch_q, b, timeout) == 0) ? 0 : -EAGAIN;
}

bool saadc_stream_batch_valid(const saadc_batch_t *b)
{
	/* Con SAADC_NBUF buffers rotando, el hardware vuelve a escribir un buffer
	 * cuando ya se completaron SAADC_NBUF-1 posteriores. */
	bool ok = ((uint32_t)(done_seq - b->seq) < (SAADC_NBUF - 1U));

	if (!ok) {
		stats.overruns++;
	}
	return ok;
}

void saadc_stream_publish_nibp(const saadc_batch_t *b)
{
	if (b->nch != NCH_WITH_NIBP || b->frames == 0) {
		return;
	}

	uint32_t dc = 0;
	uint32_t ac = 0;

	for (uint8_t i = 0; i < b->frames; i++) {
		int16_t v_dc = b->data[i * NCH_WITH_NIBP + 1];
		int16_t v_ac = b->data[i * NCH_WITH_NIBP + 2];

		dc += (uint32_t)MAX(v_dc, 0);
		ac += (uint32_t)MAX(v_ac, 0);
	}

	/* Decimación 250 -> 50 Hz con promedio de las tramas del buffer (boxcar). */
	saadc_nibp_sample_t s = {
		.dc = (uint16_t)(dc / b->frames),
		.ac = (uint16_t)(ac / b->frames),
		.idx0 = b->idx0,
	};

	if (k_msgq_put(&nibp_q, &s, K_NO_WAIT) != 0) {
		stats.nibp_dropped++;
	}
}

int saadc_stream_set_nibp(bool on, uint32_t wait_ms)
{
	if (!running) {
		return -ENODEV;
	}

	pending_nibp = on;

	int64_t t0 = k_uptime_get();

	while ((cur_nch == NCH_WITH_NIBP) != on) {
		if (!running) {
			return -ENODEV;
		}
		if ((k_uptime_get() - t0) > (int64_t)wait_ms) {
			return -ETIMEDOUT;
		}
		k_msleep(2);
	}

	if (on) {
		k_msgq_purge(&nibp_q);   /* descarta cualquier muestra anterior al cambio */
	}
	return 0;
}

int saadc_stream_read_nibp(saadc_nibp_sample_t *s, k_timeout_t timeout)
{
	return (k_msgq_get(&nibp_q, s, timeout) == 0) ? 0 : -EAGAIN;
}

void saadc_stream_get_stats(saadc_stream_stats_t *out)
{
	*out = stats;
	out->q_used = k_msgq_num_used_get(&batch_q);
}
