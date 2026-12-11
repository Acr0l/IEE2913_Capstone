/* ============================================================================
 *  nibp_control.c — SECCIÓN DE PRESIÓN (hilo de control NIBP)
 *
 *  Todo el ciclo NIBP (bomba, válvula, PAM/PAS/PAD, corte por presión máxima, alarmas
 *  0x03/0x04/0x05/0x13/0x14/0x16) se compila con CONFIG_HOLTER_ENABLE_NIBP=y (por defecto y, ver
 *  Kconfig). Con "n" este archivo solo entrega un stub: no crea hilos, no usa PWM0 (bomba) ni PWM2
 *  (válvula), no toca ningún pin (P1.11, P0.10 y P0.09 quedan DESCONECTADOS por unused_pins.c) y no
 *  habilita el riel de 6 V. El devicetree (holter_common.dtsi) declara PWM0, PWM2 y el riel; el stub es
 *  solo para bring-up.
 *
 *  REGLA DEL CICLO: una medición que empieza SIEMPRE se completa (auto-cero, inflado, retención, desinflado y
 *  estimación). No hay detectores de falla de actuación ni de salud del sensor durante el ciclo, el cero medido se
 *  acepta valga lo que valga, y ni la batería ni el RTC impiden medir. Lo ÚNICO que detiene una medición es la
 *  PRESIÓN MÁXIMA (NIBP_MAX_PRESSURE_MMHG: corte por software y comparador por hardware). Quedan además el
 *  temporizador de 180 s de manga presurizada (inalcanzable en un ciclo normal: el inflado y el desinflado tienen
 *  tope de tiempo propio) y el corte si el SAADC deja de entregar muestras (sin lectura no hay corte por presión
 *  máxima ni lazo de válvula: se abre la válvula en vez de seguir a ciegas). AL TERMINAR el ciclo, si la presión
 *  no llegó a subir (como con la válvula abierta), se informa «falla del sistema de actuación» (alarma 0x14).
 *
 *  Contenido:
 *    - La estimación PAM/PAS/PAD vive en nibp_algo.c (funciones puras, probadas en el PC con
 *       tests/test_nibp_algo.c). Este hilo solo le entrega muestras y lee el resultado.
 *    - Auto-cero por ciclo (run_autozero_phase) y conversión P = (código - zero_code) * k, con k de la recta del
 *       sensor (por defecto 80 mV = 0 mmHg y 350 mV = 190 mmHg). La muestra de presión trae idx0 (base de tiempo
 *       común con el ECG, unidades de 250 Hz).
 *    - Inflado adaptativo (objetivo según la última PAS; 180 mmHg el primero) con arranque suave, régimen
 *       al 100 % y aproximación decreciente; desinflado con duty0(P) + PI (Kp 2, Ki 4) sobre la tasa medida
 *       por regresión de 2 s, con arranque suave de la referencia y término temprano.
 *    - Planificador por SLOTS ABSOLUTOS del RTC (nibp_sched.c, puro, probado en el PC): de día cada «intervalo
 *       de día» (15 min por defecto) y de noche cada 60 min, medición de arranque a los 60 s, un reintento a los
 *       2 min de una lectura inválida (solo de día) y contadores de ciclos válidos/totales. Sin hora en el RTC
 *       usa el mismo intervalo como periodo fijo desde el inicio. El hilo no espera un periodo relativo: consulta
 *       el calendario cada NIBP_SCHED_POLL_MS (o al instante por abort/stop).
 *    - Parámetros del Modo Técnico del Nodo (nvs_thresholds.c, g_tech): polaridad del pin de la válvula, umbrales
 *       fijos del método oscilométrico (% sistólico y diastólico), recta mV/mmHg del sensor e intervalo de día.
 *       Se toman al empezar cada ciclo.
 *    - Registro en la SD (catálogo en sd_format.h): el crudo DC/AC sale en grupos de 10 pares (storage_put_pressure)
 *       y al terminar cada ciclo una marca de fin hace que se escriba la trama parcial. Eventos: inicio y fin de ciclo
 *       (con su resultado), resultado NIBP, lectura inválida, cero medido, métricas del ciclo, corte con su motivo y
 *       fase, falla del sistema de actuación (al terminar) y ciclo omitido (estado, SAADC).
 * ============================================================================ */
#include "nibp_control.h"
#include "nibp_hw.h"
#include "telemetry.h"
#include "alarm_manager.h"
#include "nvs_thresholds.h"
#include "state_machine.h"
#include "filters.h"
#include "nibp_algo.h"
#include "nibp_sched.h"
#include "nibp_health.h"
#include "battery_monitor.h"
#include "ble_gatt.h"
#include "rtc_time.h"
#include "watchdog.h"
#include "saadc_stream.h"
#include "storage_sd.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <errno.h>
#include <math.h>
#include <string.h>

LOG_MODULE_REGISTER(nibp_control, LOG_LEVEL_INF);
#if defined(CONFIG_HOLTER_ENABLE_NIBP)

/* ------------------------------------------------------------------------
 *  Periféricos: PWM0 (bomba) y PWM2 (válvula) los gobierna nibp_hw.c. La presión
 *  (DC y AC) NO se lee acá: la
 *  entrega saadc_stream.c a 50 Hz (TIMER3 -> PPI -> SAADC -> EasyDMA, promedio
 *  de 5 tramas de 250 Hz por muestra). Este hilo solo consume esas muestras
 *  con saadc_stream_read_nibp(), que además le da el ritmo exacto de 50 Hz
 *  (base de tiempo del hardware, sin deriva de k_sleep).
 * ------------------------------------------------------------------------ */

/* ------------------------------------------------------------------------
 *  Conversión ADC -> mmHg (plan §4.5, paso 8):  P = (código - zero_code) * k,  k = mV por código / mV por mmHg.
 *  Los mV por mmHg salen de la recta del sensor (por defecto 80 mV = 0 mmHg y 350 mV = 190 mmHg -> 1,4211 mV/mmHg;
 *  ajustable desde el Modo Técnico, nvs_thresholds.c) y se toman al empezar cada ciclo (cycle_load_tech_params).
 *  zero_code se mide en CADA ciclo (run_autozero_phase) y se usa siempre, valga lo que valga: el offset y la
 *  deriva del puente no entran al resultado.
 * ------------------------------------------------------------------------ */
static float zero_code = NIBP_DC_OFFSET_CODE;
static float cal_zero_mv = NIBP_DC_ZERO_MV;           /* cero de la recta vigente (solo informativo: evento del cero) */
static float mv_per_mmhg = NIBP_DC_MV_PER_MMHG;       /* pendiente de la recta vigente en el ciclo en curso */
static float mmhg_per_code = NIBP_DC_MMHG_PER_CODE;

static float adc_code_to_mmhg_dc(uint16_t code)
{
	return ((float)code - zero_code) * mmhg_per_code;
}

/* ------------------------------------------------------------------------
 *  PWM0 = bomba (NIBP_PUMP_PWM_HZ), PWM2 = válvula (NIBP_VALVE_PWM_HZ), todo en
 *  nibp_hw.c. Acá solo hay envoltorios finos. Válvula NA (normalmente abierta): ENERGIZADA = SELLADA
 *  (NIBP_VALVE_ENERGIZED_SEALS = 1), así que su "duty" es el % SELLADO.
 * ------------------------------------------------------------------------ */
static void pump_set_duty(uint8_t duty_pct)
{
	(void)nibp_hw_pump_set_duty(duty_pct);   /* duty 0 nunca falla por el riel */
}

static void valve_set_duty(uint8_t seal_pct)
{
	(void)nibp_hw_valve_set_seal_pct(seal_pct);
}

static void actuators_off(void)
{
	pump_set_duty(0);   /* también cancela la rampa de arranque suave de la bomba */
	/* válvula NA (normalmente ABIERTA hacia la atmósfera): duty 0 = sin
	 * energizar = el solenoide vuelve a su reposo mecánico y la manga se
	 * desinfla pasivamente hacia la atmósfera. Este es el estado
	 * fail-safe: duty 0 NO es "sellado",
	 * es justamente lo opuesto — es el estado en el que la válvula deja
	 * salir el aire sin intervención del firmware. */
	valve_set_duty(0);
	/* Riel de actuadores (P0.09) OFF: SIEMPRE al final de cualquier fin de ciclo o abort.
	 * Sin energía, la bomba queda parada y la válvula se abre sola (paso 3 del plan). */
	nibp_hw_rail_off();
	/* Desarma la protección por hardware del ciclo (COMP + canal PPI->GPIOTE + k_timer de 180 s,
	 * paso 5/6): no debe quedar armada entre ciclos. */
	nibp_hw_overpressure_disarm();
}

/* ------------------------------------------------------------------------
 *  Estado del ciclo en curso. No hay detectores de falla durante el ciclo (ver «Falla del sistema de actuación»
 *  en app_config.h): solo se anota la presión máxima que alcanzó el inflado, para decir AL TERMINAR si la presión
 *  no subió.
 * ------------------------------------------------------------------------ */
static nibp_cycle_metrics_t cyc_m;        /* métricas del ciclo en curso (NAN = no medida) */

static bool  cycle_faulted;   /* el ciclo en curso terminó por un corte (presión máxima, 180 s o sin muestras) */
static bool  cycle_inflated;  /* la fase de inflado llegó a correr (hay una presión máxima que mirar al final) */
static bool  cycle_act_fault; /* el último ciclo terminó y la presión no había subido: falla del sistema de actuación */
static float cycle_peak_mmhg; /* presión máxima (suavizada) vista en el inflado y la retención */
static float cycle_peak_filt; /* promedio exponencial de la presión: un pico de ruido aislado no cuenta como subida */
static float cycle_pack_v;    /* tensión del pack leída antes de este ciclo (NAN si no se pudo leer) */
static uint8_t invalid_streak;     /* lecturas INVÁLIDAS seguidas (3 levantan 0x12, plan §4.8) */
static bool    nibp_q_alarm;       /* 0x12 la levantó NIBP: solo NIBP la limpia (el ECG tiene la suya) */

/* Anota una muestra de presión para la presión máxima del ciclo (no decide nada: solo guarda el máximo). */
static void cycle_track_peak(float mmhg)
{
	cycle_peak_filt += 0.2f * (mmhg - cycle_peak_filt);   /* ~5 muestras (100 ms) */
	if (cycle_peak_filt > cycle_peak_mmhg) {
		cycle_peak_mmhg = cycle_peak_filt;
	}
}

/* true si el inflado corrió y la presión nunca subió (válvula abierta, bomba parada, manga suelta...). */
static bool cycle_pressure_never_rose(void)
{
	return cycle_inflated && cycle_peak_mmhg < NIBP_ACT_FAULT_MIN_RISE_MMHG;
}

/* Contadores de la sesión (los publica nibp_control_get_stats() para PRS-6 y la trama de cierre). */
static nibp_cycle_stats_t stats;

/* Continuidad de las muestras de presión (salto de idx0 = muestra perdida), común a todas las fases del
 * ciclo desde el inflado: la muestra siguiente a un hueco no entra en las comparaciones de salto. */
static bool     trk_have;
static uint32_t trk_expect;

static void trk_reset(void)
{
	trk_have = false;
}

static bool trk_contiguous(const saadc_nibp_sample_t *s)
{
	const bool c = !trk_have || (s->idx0 == trk_expect);

	trk_expect = s->idx0 + SAADC_NIBP_DECIMATION;
	trk_have = true;
	return c;
}

/* ------------------------------------------------------------------------
 *  Eventos hacia la SD (catálogo en sd_format.h). Siempre sin bloquear: con la SD sin sesión, o con la cola de
 *  eventos llena, el evento se descarta (queda contado). `critical` = se escribe y sincroniza al instante.
 * ------------------------------------------------------------------------ */
#define X10(f)  sdf_scale_i16((f), 10.0f)
#define X100(f) sdf_scale_i16((f), 100.0f)

static void sd_event(uint8_t kind, uint8_t code, int16_t a, int16_t b, int16_t c, bool critical)
{
	const int16_t v[3] = { a, b, c };

	(void)storage_put_event(kind, code, rtc_time_now_unix(), v, critical);
}

static uint8_t cycle_phase;       /* SDF_PHASE_*: fase en curso, para el evento de aborto */
/* Motivo del último intento que no terminó en lectura válida (Slow_Telemetry[37], ver publish_result). */
static uint8_t last_skip_reason;    /* SDF_SKIP_* */
static uint8_t last_abort_reason;   /* SDF_ABORT_* (0 = parada externa, sin falla) */
static uint8_t last_invalid_reason; /* nibp_est_status_t */
static int64_t cycle_t0_ms;       /* uptime al comenzar el ciclo */

static int16_t cycle_elapsed_ds(void)
{
	const int64_t ds = (k_uptime_get() - cycle_t0_ms) / 100;

	return (int16_t)CLAMP(ds, 0, 32767);
}

/* ------------------------------------------------------------------------
 *  nibp_abort() — punto ÚNICO por el que pasa cualquier corte del ciclo. Solo hay tres motivos, y ninguno es un
 *  juicio sobre los actuadores:
 *    - PRESIÓN MÁXIMA (software, o comparador por hardware): alarma 0x13;
 *    - manga presurizada más de NIBP_CUFF_MAX_PRESSURIZED_MS (temporizador de seguridad): alarma 0x16;
 *    - el SAADC dejó de entregar muestras de presión: sin lectura no existe el corte por presión máxima ni el
 *      lazo de la válvula, así que se abre la válvula en vez de seguir a ciegas. Sin alarma: queda en el
 *      resultado del intento (Slow_Telemetry) y en la SD.
 *  Corta bomba y válvula, apaga el riel y desarma la protección HW (actuators_off()) y registra el evento. Solo
 *  contexto de HILO (toma g_telemetry_mutex y mutexes de alarm_manager): el corte físico en sí, cuando viene de
 *  la ISR del COMP o del k_timer de 180 s, YA ocurrió sin CPU antes de llegar acá (nibp_hw_cut()); esta función
 *  solo completa la notificación.
 *
 *  NIBP_ABORT_STOP es la única excepción: la usa nibp_control_emergency_stop() (parada de sesión o Apagado
 *  Seguro pedidos por otro módulo) y NO levanta alarma propia: quien pidió la parada ya se encarga de eso.
 *
 *  Después de un corte NO hay estado de Falla ni se suspende el hilo: el ciclo termina (cycle_faulted impide que
 *  arranque la fase siguiente) y el planificador sigue con el slot siguiente. 0x13 y 0x16 se limpian con el
 *  siguiente ciclo VÁLIDO (run_deflate_phase). */
/* Despierta al planificador al instante cuando algo detiene el ciclo (corte o parada de sesión); si no,
 * el hilo vuelve a consultar el calendario cada NIBP_SCHED_POLL_MS (plan §4.2). */
K_SEM_DEFINE(nibp_wake_sem, 0, 1);

typedef enum {   /* los valores son los SDF_ABORT_* del catálogo de eventos de la SD (sd_format.h) */
	NIBP_ABORT_STOP = SDF_ABORT_STOP,                      /* parada externa (session.c / state_machine.c): sin alarma propia */
	NIBP_ABORT_OVERPRESSURE_SW = SDF_ABORT_OVERPRESSURE_SW,   /* presión máxima por software: NIBP_SW_CUT_CONSECUTIVE muestras >= NIBP_SW_CUT_MMHG */
	NIBP_ABORT_OVERPRESSURE_HW = SDF_ABORT_OVERPRESSURE_HW,   /* presión máxima por hardware: comparador (COMP), ya ejecutado sin CPU */
	NIBP_ABORT_CUFF_TIMEOUT = SDF_ABORT_CUFF_TIMEOUT,         /* manga presurizada > NIBP_CUFF_MAX_PRESSURIZED_MS (temporizador) */
	NIBP_ABORT_SENSING_FAULT = SDF_ABORT_SENSING_FAULT,       /* sin muestras de presión del SAADC */
} nibp_abort_reason_t;

static void nibp_abort(nibp_abort_reason_t reason, const char *why)
{
	actuators_off();
	k_sem_give(&nibp_wake_sem);
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	const float cuff_mmhg = g_telemetry.cuff_pressure_mmhg;   /* última presión conocida, para el evento */

	g_telemetry.pump_status = 0;
	g_telemetry.valve_status = 0;
	k_mutex_unlock(&g_telemetry_mutex);

	if (reason == NIBP_ABORT_STOP) {
		return;
	}

	LOG_ERR("NIBP: ciclo cortado (motivo %d): %s", (int)reason, (why != NULL) ? why : "");
	last_abort_reason = (uint8_t)reason;

	/* El ciclo en curso terminó por un corte: ninguna fase posterior debe arrancar. */
	cycle_faulted = true;

	switch (reason) {
	case NIBP_ABORT_OVERPRESSURE_SW:
	case NIBP_ABORT_OVERPRESSURE_HW:
		alarm_manager_raise(ALM_SOBREPRESION);
		stats.safety_aborts++;
		break;
	case NIBP_ABORT_CUFF_TIMEOUT:
		alarm_manager_raise(ALM_MANGA_PRESURIZADA);
		stats.safety_aborts++;
		break;
	default:   /* sin muestras del SAADC: sin alarma (va en el resultado del intento y en la SD) */
		break;
	}
	/* Corte con su motivo, la fase y la última presión conocida (crítico: se sincroniza al instante). */
	sd_event(SDF_EVT_ABORT, (uint8_t)reason, (int16_t)cycle_phase, X10(cuff_mmhg), cycle_elapsed_ds(), true);
	/* Sin state_machine_on_critical_fault(): el sistema sigue en adquisición ECG y el monitoreo continúa. */
}

void nibp_control_emergency_stop(void)
{
	nibp_abort(NIBP_ABORT_STOP, NULL);
}

/* ------------------------------------------------------------------------
 *  Estimación online de PAM/PAS/PAD (paso 7): la hace nibp_algo.c (puro, sin Zephyr), con el
 *  método del informe: extremos locales de la AC filtrada, envolvente, PAM en la amplitud máxima,
 *  PAS al 70 % en la rama de alta presión y PAD al 65 % en la de baja. Si falta cualquier cruce la
 *  lectura es INVÁLIDA (no se devuelve el primer/último punto como valor por defecto).
 *  Estado estático: 400 entradas x 4 B = 1,6 KB.
 * ------------------------------------------------------------------------ */
static nibp_algo_t env;

static nibp_est_params_t est_params = {   /* sbp_ratio y dbp_ratio se actualizan en cada ciclo (Modo Técnico) */
	.sbp_ratio = NIBP_SBP_RATIO,
	.dbp_ratio = NIBP_DBP_RATIO,
	.smooth_n = NIBP_ENV_SMOOTH_N,
	.min_beats = NIBP_MIN_BEATS,
	.min_side_points = NIBP_MIN_SIDE_POINTS,
	.pp_min_mmhg = NIBP_PULSE_PRESSURE_MIN,
	.pp_max_mmhg = NIBP_PULSE_PRESSURE_MAX,
};

/* Estados del lazo de desinflado: estáticos (no caben en la pila de 3 KB del hilo). */
static nibp_lp_t    p_lp;     /* presión de manga suavizada (~0,3 Hz): eje de presión de la envolvente */
static nibp_slope_t p_slope;  /* ventana de regresión: tasa y presión actual del lazo de la válvula */
static nibp_defl_ctrl_t defl; /* PI de la válvula (nibp_algo.c) */
static const nibp_defl_params_t defl_params = {
	.kp = NIBP_DEFLATE_KP,
	.ki = NIBP_DEFLATE_KI,
	.rate_target = NIBP_DEFLATE_RATE_TARGET,
	.softstart_s = NIBP_DEFLATE_SOFTSTART_S,
	.duty_min = NIBP_DEFLATE_DUTY_MIN,
	.duty_max = NIBP_DEFLATE_DUTY_MAX,
	.slew_pct_s = NIBP_DEFLATE_DUTY_SLEW_PCT_S,
	.i_limit = NIBP_DEFLATE_I_LIMIT,
};

/* Resultado del último ciclo, para que el planificador decida el reintento (S4). Arranca en ABORTED en
 * cada ciclo: solo run_deflate_phase() lo pasa a VALID/INVALID al llegar a la estimación. */
typedef enum {   /* los valores son los SDF_OUT_* del evento de fin de ciclo (sd_format.h) */
	CYCLE_SKIPPED = SDF_OUT_SKIPPED,   /* no partió: una guarda falló o el SAADC no cambió de modo */
	CYCLE_ABORTED = SDF_OUT_ABORTED,   /* partió y terminó por falla, parada o apagado: sin reintento */
	CYCLE_INVALID = SDF_OUT_INVALID,   /* terminó, pero la estimación fue inválida (calidad): reintento único de día */
	CYCLE_VALID = SDF_OUT_VALID,
} cycle_outcome_t;

static cycle_outcome_t cycle_outcome;

/* Objetivo de inflado (PRS-1). `next_target_mmhg` lo fija el resultado del ciclo anterior; se
 * vuelve a NIBP_INFLATE_FIRST_TARGET_MMHG al terminar la sesión (hilo, estado Reposo). */
static float next_target_mmhg = NIBP_INFLATE_FIRST_TARGET_MMHG;
static float cycle_target_mmhg = NIBP_INFLATE_FIRST_TARGET_MMHG;
static float inflate_end_mmhg;   /* última presión leída al terminar el inflado */

/* duty0(P): duty inicial (% sellado) de la válvula según la presión. TODO-CONFIRM con VT-07. */
static float duty0_for(float p_mmhg)
{
	static const float tab[][2] = NIBP_DEFLATE_DUTY0_TABLE;
	const size_t n = ARRAY_SIZE(tab);

	if (p_mmhg <= tab[0][0]) {
		return tab[0][1];
	}
	for (size_t i = 1; i < n; i++) {
		if (p_mmhg <= tab[i][0]) {
			const float f = (p_mmhg - tab[i - 1][0]) / (tab[i][0] - tab[i - 1][0]);

			return tab[i - 1][1] + f * (tab[i][1] - tab[i - 1][1]);
		}
	}
	return tab[n - 1][1];
}

/* ------------------------------------------------------------------------
 *  Hilo de Control NIBP
 * ------------------------------------------------------------------------ */
#define NIBP_STACK_SIZE 3072   /* +1 KB: LOG_* con floats y las llamadas a nibp_algo */
K_THREAD_STACK_DEFINE(nibp_stack, NIBP_STACK_SIZE);
static struct k_thread nibp_tid;

static iir_bandpass_t nibp_ac_filter;

/* true si el ciclo NIBP debe abortarse porque el sistema salió de los
 * estados NIBP (Session_Control stop -> Reposo, Falla, Apagado Seguro).
 * Así el hilo no sigue inflando/desinflando ni, al terminar, fuerza el
 * estado de vuelta a adquisición "reviviendo" una sesión ya detenida. */
static bool nibp_cycle_should_abort(void)
{
	system_state_t st = state_machine_get();

	return (st != SYS_STATE_NIBP_ACQUISITION && st != SYS_STATE_NIBP_DEFLATE);
}

/* Espera la siguiente muestra de presión de 50 Hz. Devuelve false si no llegó
 * (timeout de NIBP_SAMPLE_WAIT_MS). `misses` cuenta timeouts consecutivos: con
 * NIBP_SAMPLE_MISS_MAX seguidos el sensado se considera caído. */
static bool nibp_next_sample(saadc_nibp_sample_t *s, uint32_t *misses)
{
	if (saadc_stream_read_nibp(s, K_MSEC(NIBP_SAMPLE_WAIT_MS)) == 0) {
		*misses = 0;
		return true;
	}
	(*misses)++;
	return false;
}

/* Muestras de presión crudas hacia la SD: se acumulan SD_PRESSURE_ITEM_SAMPLES (10 pares = 0.2 s a 50 Hz) por grupo
 * y el grupo sale por storage_put_pressure(); el hilo SD ensambla 12 grupos por trama de 512 B. El índice del grupo
 * es el idx0 de la PRIMERA muestra, en unidades de 250 Hz: la misma base de tiempo del ECG, así el offline alinea
 * ambas señales sin depender del RTC y un hueco se ve como un salto de índice (consecutivas distan
 * SAADC_NIBP_DECIMATION = 5). Al terminar el ciclo se envía la marca de fin (storage_put_pressure_end) para que el
 * hilo SD escriba la trama parcial con su n. */
static uint16_t prs_dc[SD_PRESSURE_ITEM_SAMPLES];
static uint16_t prs_ac[SD_PRESSURE_ITEM_SAMPLES];
static uint8_t  prs_blk_n;
static uint32_t prs_blk_idx0;
static uint32_t prs_blk_t;
static uint32_t prs_next_idx;     /* idx0 esperado de la próxima muestra */
static int64_t  cuff_pressurized_since_ms;

static void prs_flush(void)
{
	if (prs_blk_n > 0U) {
		(void)storage_put_pressure(prs_blk_t, prs_blk_idx0, prs_dc, prs_ac, prs_blk_n);
		prs_blk_n = 0;
	}
}

static void prs_push(const saadc_nibp_sample_t *smp)
{
	if (prs_blk_n > 0U && smp->idx0 != prs_next_idx) {
		prs_flush();   /* muestra perdida: el grupo no mezcla muestras no contiguas */
	}
	if (prs_blk_n == 0U) {
		prs_blk_t = rtc_time_now_unix();
		prs_blk_idx0 = smp->idx0;
	}
	prs_dc[prs_blk_n] = smp->dc;
	prs_ac[prs_blk_n] = smp->ac;
	prs_blk_n++;
	prs_next_idx = smp->idx0 + SAADC_NIBP_DECIMATION;
	if (prs_blk_n >= SD_PRESSURE_ITEM_SAMPLES) {
		prs_flush();
	}
}

/* ------------------------------------------------------------------------
 *  Auto-cero (plan §3.2, paso 8). Con riel ENCENDIDO, válvula sin energía (abierta) y bomba parada: se descartan
 *  NIBP_SENSOR_SETTLE_MS (transitorio del pasa-banda AC al activar los canales) y se promedian
 *  NIBP_ZERO_MS de DC -> zero_code. El cero medido se usa SIEMPRE: no hay ventana de aceptación, y ningún valor
 *  (80 mV, 300 mV, lo que sea) detiene el ciclo. Devuelve false solo si la sesión se detuvo o el SAADC no
 *  entregó muestras.
 * ------------------------------------------------------------------------ */
static bool run_autozero_phase(void)
{
	cycle_phase = SDF_PHASE_ZERO;
	/* Estado conocido: bomba y válvula a duty 0 y protección desarmada. */
	actuators_off();
	/* Polaridad vigente del pin de la válvula (Modo Técnico): se aplica con el riel apagado, antes de dar energía. */
	(void)nibp_hw_valve_set_inverted(g_tech.valve_inverted != 0.0f);
	/* El cero se mide con el riel de actuadores ENCENDIDO pero la válvula SIN energía (abierta: la manga queda a la
	 * atmósfera) y la bomba parada. Así el sensor y su etapa analógica tienen la MISMA alimentación que durante el
	 * inflado y el desinflado (en la PCB cuelgan del riel). */
	if (nibp_hw_rail_on() != 0) {
		LOG_WRN("NIBP: no se pudo encender el riel para el auto-cero; se mide igual");
	}
	(void)nibp_hw_valve_set_seal_pct(0);   /* válvula NA sin energía = abierta (rail_on ya la dejó en 0) */
	(void)nibp_hw_pump_set_duty(0);

	const uint32_t settle_n = (NIBP_SENSOR_SETTLE_MS * NIBP_SAMPLE_RATE_HZ) / 1000U;
	const uint32_t zero_n = (NIBP_ZERO_MS * NIBP_SAMPLE_RATE_HZ) / 1000U;
	const int64_t t_limit_ms = NIBP_SENSOR_SETTLE_MS + NIBP_ZERO_MS + 2000;
	const int64_t t_start = k_uptime_get();
	uint32_t misses = 0;
	uint32_t n = 0;
	uint64_t sum = 0;

	while (n < settle_n + zero_n) {
		watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_NIBP);
		/* Primero "¿se detuvo la sesión?" y recién después el conteo de muestras perdidas (plan §4.8). */
		if (nibp_cycle_should_abort()) {
			nibp_control_emergency_stop();
			return false;
		}
		if ((k_uptime_get() - t_start) > t_limit_ms) {
			nibp_abort(NIBP_ABORT_SENSING_FAULT, "auto-cero: el SAADC no entrega muestras a tiempo");
			return false;
		}

		saadc_nibp_sample_t smp;

		if (!nibp_next_sample(&smp, &misses)) {
			if (misses >= NIBP_SAMPLE_MISS_MAX) {
				nibp_abort(NIBP_ABORT_SENSING_FAULT, "sin muestras de presión en el auto-cero (SAADC)");
				return false;
			}
			continue;
		}
		n++;
		if (n > settle_n) {
			sum += smp.dc;
			/* La ventana del cero también va cruda a la SD: el offline puede recalcular zero_code
			 * con los mismos datos sin depender del evento de métricas. */
			prs_push(&smp);
		}
	}
	prs_flush();

	const float z = (float)sum / (float)zero_n;
	const float z_mv = z * ADC_MV_PER_CODE;
	const float z_mmhg = (z_mv - cal_zero_mv) / mv_per_mmhg;   /* corrimiento respecto del cero de la recta */

	/* El cero medido se acepta tal cual: es el 0 mmHg de este ciclo. */
	zero_code = z;
	cyc_m.v[NIBP_M_ZERO] = z_mmhg;
	sd_event(SDF_EVT_SENSOR, 0, X100(z_mmhg), X10(z_mv), 0, false);
	LOG_INF("NIBP: auto-cero = %.1f mV (código %.1f; %+.1f mmHg respecto del cero de la recta, %.4f mV/mmHg)",
		(double)z_mv, (double)z, (double)z_mmhg, (double)mv_per_mmhg);

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.cuff_pressure_mmhg = 0.0f;
	k_mutex_unlock(&g_telemetry_mutex);
	return true;
}

static void run_inflate_phase(void)
{
	cycle_phase = SDF_PHASE_INFLATE;
	cuff_pressurized_since_ms = k_uptime_get();
	inflate_end_mmhg = 0.0f;
	cycle_inflated = true;
	cycle_peak_mmhg = 0.0f;
	cycle_peak_filt = 0.0f;
	/* 0x16 y 0x13 NO se limpian al empezar el ciclo: siguen levantadas hasta el siguiente ciclo
	 * VÁLIDO (plan §4.8, run_deflate_phase). */

	/* Un error al mandar el riel, la válvula o la bomba NO corta el ciclo: queda en el log y, si por eso la
	 * presión no sube, se informa al terminar (falla del sistema de actuación). */
	if (nibp_hw_rail_on() != 0) {
		LOG_WRN("NIBP: no se pudo encender el riel de actuadores (P0.09); el ciclo sigue");
	}

	/* Presión máxima por hardware (COMP + PPI + GPIOTE sobre P0.09) y temporizador de seguridad de
	 * NIBP_CUFF_MAX_PRESSURIZED_MS: se arman ANTES de sellar/inflar. El disparo del comparador es una tensión:
	 * cero de ESTE ciclo + presión máxima x mV/mmHg de la recta vigente. Si el COMP/GPIOTE no están disponibles
	 * el ciclo SIGUE con el corte por software de abajo. */
	const float zero_mv = zero_code * ADC_MV_PER_CODE;
	const float trip_f = zero_mv + NIBP_HW_CUT_MMHG * mv_per_mmhg + 0.5f;
	const uint32_t trip_mv = (trip_f > 0.0f) ? (uint32_t)trip_f : 0U;

	if (trip_mv > 2400U || trip_f > (float)ADC_VDD_MV) {
		/* No detiene nada (el cero se acepta siempre), pero queda dicho: con el cero tan alto la presión máxima
		 * cae fuera del rango del comparador (2,4 V) o del ADC, y ese corte no puede actuar. */
		LOG_WRN("NIBP: cero de %.0f mV: la presión máxima quedaría en %u mV, fuera del rango del %s", (double)zero_mv,
			(unsigned)trip_mv, (trip_f > (float)ADC_VDD_MV) ? "ADC y del comparador" : "comparador");
	}
	if (nibp_hw_overpressure_arm(trip_mv) != 0) {
		LOG_WRN("NIBP: corte por hardware (COMP) no disponible: el ciclo sigue solo con el corte por software");
	} else {
		const uint32_t real_mv = nibp_hw_overpressure_trip_mv();

		LOG_INF("NIBP: corte por hardware armado en %u mV (%.0f mmHg sobre el cero de %.0f mV)", (unsigned)real_mv,
			(double)(((float)real_mv - zero_mv) / mv_per_mmhg), (double)zero_mv);
	}

	trk_reset();

	/* Válvula sellada ANTES de encender la bomba (energizada = sellada). */
	if (nibp_hw_valve_set_seal_pct(100) != 0) {
		LOG_WRN("NIBP: no se pudo sellar la válvula; el ciclo sigue");
	}

	/* Perfil de la bomba (app_config.h): arranque suave de NIBP_PUMP_START_DUTY_PCT (30 %) a
	 * NIBP_PUMP_RUN_DUTY_PCT (100 %) en NIBP_PUMP_RAMP_STEPS x NIBP_PUMP_RAMP_STEP_MS, régimen a 100 % y
	 * aproximación decreciente en los últimos NIBP_INFLATE_APPROACH_MMHG. La rampa la avanza este mismo
	 * lazo con nibp_hw_pump_ramp_tick(). */
	if (nibp_hw_pump_ramp_start() != 0) {
		LOG_WRN("NIBP: no se pudo arrancar la bomba; el ciclo sigue");
	}

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.pump_status = 1;
	g_telemetry.valve_status = 0;
	k_mutex_unlock(&g_telemetry_mutex);

	const int64_t t_start = k_uptime_get();
	uint32_t misses = 0;
	float start_mmhg = 0.0f;
	bool have_start = false;
	uint32_t sw_cut_streak = 0;

	/* La bomba se corta en (objetivo - NIBP_INFLATE_LEAD_MMHG): la presión sigue subiendo unos mmHg
	 * por la inercia (PRS-1, objetivo adaptativo según la última PAS válida). */
	const float cut_mmhg = cycle_target_mmhg - NIBP_INFLATE_LEAD_MMHG;
	const float approach_mmhg = cut_mmhg - NIBP_INFLATE_APPROACH_MMHG;
	bool approaching = false;
	uint8_t approach_duty = NIBP_PUMP_RUN_DUTY_PCT;
	bool approach_off = false;     /* la presión se estancó en la aproximación: bomba a régimen hasta el corte */
	float approach_best = -1.0f;   /* mayor presión vista en la aproximación ... */
	int64_t approach_best_ms = 0;  /* ... y cuándo */
	bool reached = false;

	LOG_INF("NIBP: inflando hasta %.0f mmHg (corte de bomba en %.0f)", (double)cycle_target_mmhg,
		(double)cut_mmhg);

	while ((k_uptime_get() - t_start) < NIBP_INFLATE_TIMEOUT_MS) {
		if (nibp_cycle_should_abort()) {
			nibp_control_emergency_stop();
			return;
		}

		/* Presión máxima por hardware (COMP) o temporizador de 180 s: el corte del riel YA
		 * ocurrió sin CPU; esto solo completa la notificación (alarma + registro) en <= 20 ms,
		 * el período de este lazo. */
		nibp_hw_cut_reason_t hw_cut;

		if (nibp_hw_cut_pending(&hw_cut)) {
			if (hw_cut == NIBP_HW_CUT_TIMEOUT) {
				nibp_abort(NIBP_ABORT_CUFF_TIMEOUT,
					   "temporizador de seguridad de 180 s (corte de respaldo)");
			} else {
				nibp_abort(NIBP_ABORT_OVERPRESSURE_HW,
					   "presión máxima: corte por hardware (COMP) durante el inflado");
			}
			return;
		}

		/* Arranque suave de la bomba: avanza el escalón según el tiempo (no bloquea). Dentro de la zona
		 * de aproximación manda el perfil de aproximación (más abajo), no la rampa. */
		if (!approaching || approach_off) {
			(void)nibp_hw_pump_ramp_tick();   /* sin rampa activa no hace nada */
		}

		saadc_nibp_sample_t smp;

		if (!nibp_next_sample(&smp, &misses)) {
			/* Sin lectura de presión NO se puede seguir bombeando a ciegas
			 * (el corte por presión máxima depende de esta lectura). */
			if (misses >= NIBP_SAMPLE_MISS_MAX) {
				nibp_abort(NIBP_ABORT_SENSING_FAULT,
					   "sin muestras de presión durante el inflado (SAADC)");
				return;
			}
			continue;
		}

		float mmhg = adc_code_to_mmhg_dc(smp.dc);

		inflate_end_mmhg = mmhg;
		cycle_track_peak(mmhg);
		k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
		g_telemetry.cuff_pressure_mmhg = mmhg;
		k_mutex_unlock(&g_telemetry_mutex);

		/* El inflado también va crudo a la SD: el registro del ciclo queda completo (el análisis local del
		 * Nodo y el offline ven la subida, el sobrepaso y la retención). */
		prs_push(&smp);
		(void)trk_contiguous(&smp);   /* solo mantiene el índice esperado para la fase siguiente */

		/* --- PRESIÓN MÁXIMA por software: se exigen NIBP_SW_CUT_CONSECUTIVE muestras SEGUIDAS (20 ms
		 * cada una) >= NIBP_SW_CUT_MMHG, no una sola, para no cortar por un pico aislado de ruido. --- */
		if (mmhg >= NIBP_SW_CUT_MMHG) {
			sw_cut_streak++;
			if (sw_cut_streak >= NIBP_SW_CUT_CONSECUTIVE) {
				LOG_ERR("NIBP: presión máxima alcanzada (%.1f mmHg)", (double)mmhg);
				nibp_hw_cut();   /* corte inmediato de bajo nivel, sin esperar a nibp_abort() */
				nibp_abort(NIBP_ABORT_OVERPRESSURE_SW, "presión máxima: corte por software durante el inflado");
				return;
			}
		} else {
			sw_cut_streak = 0;
		}

		if (!have_start) {
			start_mmhg = mmhg;
			have_start = true;
		}

		/* Aproximación (sin sobrepaso): en los últimos NIBP_INFLATE_APPROACH_MMHG el duty baja linealmente de
		 * NIBP_PUMP_RUN_DUTY_PCT a NIBP_PUMP_APPROACH_DUTY_PCT; nunca sube respecto del duty vigente (la
		 * rampa de arranque pudo no haber terminado). */
		if (approaching && !approach_off) {
			const int64_t now_ms = k_uptime_get();

			if (mmhg > approach_best + NIBP_APPROACH_STALL_MMHG) {
				approach_best = mmhg;
				approach_best_ms = now_ms;
			} else if ((now_ms - approach_best_ms) > NIBP_APPROACH_STALL_MS) {
				/* Contrapresión alta y poco duty: la bomba no avanza. Vuelve a régimen; el corte sigue en
				 * cut_mmhg (el sobrepaso con una bomba que apenas avanzaba es mínimo). */
				approach_off = true;
				pump_set_duty(NIBP_PUMP_RUN_DUTY_PCT);
				LOG_WRN("NIBP: la bomba se estancó en la aproximación (%.0f mmHg con %u %%): vuelve a %u %%",
					(double)mmhg, (unsigned)approach_duty, (unsigned)NIBP_PUMP_RUN_DUTY_PCT);
			}
		}
		if (!approach_off && mmhg >= approach_mmhg && mmhg < cut_mmhg) {
			if (!approaching) {
				approach_best = mmhg;
				approach_best_ms = k_uptime_get();
			}
			const float f = (mmhg - approach_mmhg) / (cut_mmhg - approach_mmhg);
			const float duty_f = (float)NIBP_PUMP_RUN_DUTY_PCT -
					     f * (float)(NIBP_PUMP_RUN_DUTY_PCT - NIBP_PUMP_APPROACH_DUTY_PCT);
			uint8_t duty = (uint8_t)(duty_f + 0.5f);

			if (approaching && duty > approach_duty) {
				duty = approach_duty;   /* monótono: el ruido no hace subir la bomba de nuevo */
			}
			if (!approaching || duty != approach_duty) {
				pump_set_duty(duty);   /* cancela la rampa si seguía */
				approach_duty = duty;
			}
			approaching = true;
		}

		if (mmhg >= cut_mmhg) {
			pump_set_duty(0);   /* corta ya (y cancela la rampa si seguía) */
			reached = true;
			break;              /* objetivo adaptativo alcanzado (PRS-1) */
		}

		watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_NIBP);
	}

	pump_set_duty(0);

	/* Métrica del ciclo: tasa media de inflado (solo informativa). */
	const float inflate_s = (float)(k_uptime_get() - t_start) / 1000.0f;

	if (have_start && inflate_s > 1.0f) {
		cyc_m.v[NIBP_M_INFLATE_RATE] = (inflate_end_mmhg - start_mmhg) / inflate_s;
	}

	if (!reached) {
		/* Tope de NIBP_INFLATE_TIMEOUT_MS sin llegar al objetivo: el ciclo sigue con la presión alcanzada y la
		 * estimación dirá si alcanzó para una lectura. No se corta ni se juzga nada acá. */
		LOG_WRN("NIBP: tope de inflado (%d s): %.0f mmHg de %.0f (máxima %.0f)", NIBP_INFLATE_TIMEOUT_MS / 1000,
			(double)inflate_end_mmhg, (double)cycle_target_mmhg, (double)cycle_peak_mmhg);
	}
}

/* Presión máxima por hardware (COMP) o temporizador de 180 s pendiente: el corte del riel YA ocurrió sin CPU; esto
 * completa la notificación. true = ya cortó (el llamador sale). Para la retención; los lazos de inflado y
 * desinflado conservan su versión en línea. */
static bool handle_hw_cut(void)
{
	nibp_hw_cut_reason_t hw_cut;

	if (!nibp_hw_cut_pending(&hw_cut)) {
		return false;
	}
	prs_flush();
	if (hw_cut == NIBP_HW_CUT_TIMEOUT) {
		nibp_abort(NIBP_ABORT_CUFF_TIMEOUT, "temporizador de seguridad de 180 s (corte de respaldo)");
	} else {
		nibp_abort(NIBP_ABORT_OVERPRESSURE_HW, "presión máxima: corte por hardware (COMP)");
	}
	return true;
}

/* Corte SW: NIBP_SW_CUT_CONSECUTIVE muestras SEGUIDAS >= NIBP_SW_CUT_MMHG. true = ya abortó. */
static bool handle_sw_cut(float mmhg, uint32_t *streak)
{
	if (mmhg < NIBP_SW_CUT_MMHG) {
		*streak = 0;
		return false;
	}
	if (++(*streak) < NIBP_SW_CUT_CONSECUTIVE) {
		return false;
	}
	LOG_ERR("NIBP: presión máxima alcanzada (%.1f mmHg)", (double)mmhg);
	prs_flush();
	nibp_hw_cut();   /* corte inmediato de bajo nivel, sin esperar a nibp_abort() */
	nibp_abort(NIBP_ABORT_OVERPRESSURE_SW, "presión máxima: corte por software");
	return true;
}


/* ------------------------------------------------------------------------
 *  RETENCIÓN: bomba parada y válvula sellada durante NIBP_HOLD_SETTLE_MS, solo para que pase el rebote del paro
 *  de la bomba antes de empezar a regular el desinflado. No se mide fuga ni se juzga nada; sigue vigente el corte
 *  por presión máxima.
 * ------------------------------------------------------------------------ */
static void run_hold_phase(void)
{
	cycle_phase = SDF_PHASE_HOLD;
	pump_set_duty(0);   /* la retención no admite una bomba encendida */
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.pump_status = 0;
	k_mutex_unlock(&g_telemetry_mutex);

	const int64_t t_start = k_uptime_get();
	uint32_t misses = 0;
	uint32_t sw_cut_streak = 0;

	while ((k_uptime_get() - t_start) < NIBP_HOLD_SETTLE_MS) {
		/* Primero "¿se detuvo la sesión?" y recién después el conteo de muestras perdidas (plan §4.8). */
		if (nibp_cycle_should_abort()) {
			prs_flush();
			nibp_control_emergency_stop();
			return;
		}
		if (handle_hw_cut()) {
			return;
		}

		saadc_nibp_sample_t smp;

		if (!nibp_next_sample(&smp, &misses)) {
			if (misses >= NIBP_SAMPLE_MISS_MAX) {
				prs_flush();
				nibp_abort(NIBP_ABORT_SENSING_FAULT, "sin muestras de presión durante la retención (SAADC)");
				return;
			}
			continue;
		}

		const float mmhg = adc_code_to_mmhg_dc(smp.dc);

		inflate_end_mmhg = mmhg;   /* el desinflado parte (duty0) de la presión REAL tras la retención */
		cycle_track_peak(mmhg);
		k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
		g_telemetry.cuff_pressure_mmhg = mmhg;
		k_mutex_unlock(&g_telemetry_mutex);

		prs_push(&smp);
		(void)trk_contiguous(&smp);

		if (handle_sw_cut(mmhg, &sw_cut_streak)) {
			return;
		}
		watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_NIBP);
	}
}

static void run_deflate_phase(void)
{
	cycle_phase = SDF_PHASE_DEFLATE;
	if (state_machine_get() != SYS_STATE_NIBP_ACQUISITION) {
		nibp_control_emergency_stop();
		return;
	}
	state_machine_set(SYS_STATE_NIBP_DEFLATE);

	pump_set_duty(0);

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.pump_status = 0;
	g_telemetry.valve_status = 1;
	k_mutex_unlock(&g_telemetry_mutex);

	nibp_algo_init(&env, NIBP_MIN_PEAK_AMPLITUDE, NIBP_MIN_PEAK_SEP_SAMPLES);
	nibp_lp_init(&p_lp, NIBP_PRESSURE_SMOOTH_HZ, (float)NIBP_SAMPLE_RATE_HZ);
	nibp_slope_init(&p_slope, NIBP_SAMPLE_RATE_HZ * NIBP_DEFLATE_RATE_WINDOW_S);
	iir_bandpass_init(&nibp_ac_filter, NIBP_IIR_BANDPASS_LOW_HZ,
			   NIBP_IIR_BANDPASS_HIGH_HZ, NIBP_SAMPLE_RATE_HZ);

	/* Transición suave: la válvula sigue SELLADA (como en la retención) y el controlador la abre de a poco
	 * (pendiente máxima NIBP_DEFLATE_DUTY_SLEW_PCT_S) mientras la tasa de referencia sube de 0 a la meta en
	 * NIBP_DEFLATE_SOFTSTART_S: no hay escalón de caudal ni sobrepaso de la tasa al empezar. */
	nibp_defl_init(&defl, &defl_params, NIBP_DEFLATE_DUTY_MAX);
	float valve_duty = defl.duty;
	float rate = 0.0f;           /* última tasa medida, mmHg/s (positiva = bajando) */
	bool  fast_deflate = false;  /* la tasa superó NIBP_DEFLATE_RATE_FAST_MMHG_S alguna vez */
	bool  early_end = false;

	valve_set_duty((uint8_t)(valve_duty + 0.5f));
	LOG_INF("NIBP: desinflando desde %.0f mmHg (meta %.1f mmHg/s, Kp %.1f, Ki %.1f)", (double)inflate_end_mmhg,
		(double)NIBP_DEFLATE_RATE_TARGET, (double)NIBP_DEFLATE_KP, (double)NIBP_DEFLATE_KI);

	const uint32_t ctrl_len = (NIBP_SAMPLE_RATE_HZ * NIBP_DEFLATE_CTRL_PERIOD_MS) / 1000U;
	const uint16_t min_fill = (uint16_t)(NIBP_SAMPLE_RATE_HZ * NIBP_DEFLATE_RATE_MIN_FILL_S);
	int64_t t_start = k_uptime_get();
	uint32_t misses = 0;
	float mmhg = 0.0f;
	float start_mmhg = -1.0f;
	uint32_t ctrl_samples = 0;
	uint32_t sw_cut_streak = 0;
	uint32_t idx_gaps = 0;
	bool aborted = false;

	while ((k_uptime_get() - t_start) < NIBP_DEFLATE_TIMEOUT_MS) {
		/* Primero "¿abortar?" y recién después el conteo de muestras perdidas (plan §4.8). */
		if (nibp_cycle_should_abort()) {
			aborted = true;
			break;
		}

		/* Corte por hardware (COMP) o temporizador de 180 s (paso 5/6): el corte del riel YA
		 * ocurrió sin CPU; esto solo completa la notificación en <= 20 ms. */
		nibp_hw_cut_reason_t hw_cut;

		if (nibp_hw_cut_pending(&hw_cut)) {
			prs_flush();
			if (hw_cut == NIBP_HW_CUT_TIMEOUT) {
				nibp_abort(NIBP_ABORT_CUFF_TIMEOUT,
					   "temporizador de seguridad de 180 s (corte de respaldo)");
			} else {
				nibp_abort(NIBP_ABORT_OVERPRESSURE_HW,
					   "presión máxima: corte por hardware (COMP) durante el desinflado");
			}
			return;
		}

		/* El ritmo de 50 Hz lo marca el hardware: este bloqueo dura hasta la próxima muestra. */
		saadc_nibp_sample_t smp;

		if (!nibp_next_sample(&smp, &misses)) {
			if (misses >= NIBP_SAMPLE_MISS_MAX) {
				prs_flush();
				nibp_abort(NIBP_ABORT_SENSING_FAULT,
					   "sin muestras de presión durante el desinflado (SAADC)");
				return;
			}
			continue;
		}

		/* Muestra perdida (salto de idx0): la ventana de la tasa se descarta para que el hueco no
		 * sesgue la pendiente; el lazo vuelve a corregir cuando se llena otra vez (3 s). */
		const bool contiguous = trk_contiguous(&smp);

		if (!contiguous) {
			idx_gaps++;
			nibp_slope_reset(&p_slope);
		}

		mmhg = adc_code_to_mmhg_dc(smp.dc);

		/* Señal neumática CRUDA (DC + AC) a la SD a 50 Hz, además del resultado final. */
		prs_push(&smp);

		k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
		g_telemetry.cuff_pressure_mmhg = mmhg;
		k_mutex_unlock(&g_telemetry_mutex);

		/* Presión suavizada (eje de presión de la envolvente y base de la tasa). El corte SW de más
		 * abajo usa la muestra SIN suavizar. */
		const float p_s = nibp_lp_apply(&p_lp, mmhg);

		nibp_slope_push(&p_slope, p_s);

		/* La ruta AC ya viene pre-amplificada/pasabanda por hardware (Sección III-A1); este IIR es
		 * el filtrado ONLINE adicional (0,5-5 Hz, 1er orden) sobre la muestra digital de 50 Hz. */
		const float ac_filtered = iir_bandpass_apply(&nibp_ac_filter, (float)smp.ac);
		const bool new_entry = nibp_algo_feed(&env, ac_filtered, p_s);

		/* --- PRESIÓN MÁXIMA por software: NIBP_SW_CUT_CONSECUTIVE muestras SEGUIDAS. --- */
		if (mmhg >= NIBP_SW_CUT_MMHG) {
			sw_cut_streak++;
			if (sw_cut_streak >= NIBP_SW_CUT_CONSECUTIVE) {
				LOG_ERR("NIBP: presión máxima alcanzada durante el desinflado (%.1f mmHg)", (double)mmhg);
				prs_flush();
				nibp_hw_cut();   /* corte inmediato de bajo nivel, sin esperar a nibp_abort() */
				nibp_abort(NIBP_ABORT_OVERPRESSURE_SW, "presión máxima: corte por software durante el desinflado");
				return;
			}
		} else {
			sw_cut_streak = 0;
		}

		/* --- Lazo de la válvula (PRS-4, §4.4), cada NIBP_DEFLATE_CTRL_PERIOD_MS: PI sobre la tasa con
		 * referencia de arranque suave (nibp_defl_update, nibp_algo.c). La tasa y la presión actual salen de
		 * la regresión de NIBP_DEFLATE_RATE_WINDOW_S; hasta tener NIBP_DEFLATE_RATE_MIN_FILL_S de ventana el
		 * duty no se mueve (válvula sellada). Válvula NA: duty = fracción SELLADA. --- */
		if (start_mmhg < 0.0f) {
			start_mmhg = mmhg;
		}
		if (++ctrl_samples >= ctrl_len) {
			ctrl_samples = 0;

			float slope = 0.0f;
			float p_hat = p_s;
			const bool ready = (p_slope.n >= min_fill) && nibp_slope_fit(&p_slope, &slope, &p_hat);

			if (ready) {
				rate = -slope * (float)NIBP_SAMPLE_RATE_HZ;
				if (rate > NIBP_DEFLATE_RATE_FAST_MMHG_S && !fast_deflate) {
					fast_deflate = true;
					LOG_WRN("NIBP: desinflado rápido (%.1f mmHg/s): lectura marcada", (double)rate);
				}
			}
			valve_duty = nibp_defl_update(&defl, ready, p_hat, rate, duty0_for(p_hat),
						      (float)NIBP_DEFLATE_CTRL_PERIOD_MS / 1000.0f);
			valve_set_duty((uint8_t)(valve_duty + 0.5f));
		}

		/* PRS-4 / 0x16: la manga no puede seguir presurizada más de 180 s. Respaldo POR SOFTWARE del
		 * k_timer de nibp_hw.c (paso 6). Se abre la válvula. */
		if ((k_uptime_get() - cuff_pressurized_since_ms) >= NIBP_CUFF_MAX_PRESSURIZED_MS) {
			LOG_ERR("NIBP: manga presurizada más de %d s", NIBP_CUFF_MAX_PRESSURIZED_MS / 1000);
			prs_flush();
			nibp_abort(NIBP_ABORT_CUFF_TIMEOUT, "manga presurizada mas del maximo (respaldo SW)");
			return;
		}

		/* Fin del desinflado, lo que ocurra primero: P <= NIBP_DEFLATE_END_MMHG, término temprano
		 * (amplitud < 40 % del máximo durante 5 latidos y lectura ya válida) o el tope de la fase. */
		if (new_entry &&
		    nibp_algo_early_end(&env, &est_params, NIBP_EARLY_END_FRAC, NIBP_EARLY_END_BEATS)) {
			early_end = true;
			LOG_INF("NIBP: término temprano a %.0f mmHg (%u entradas de envolvente)", (double)mmhg,
				(unsigned)env.count);
			break;
		}
		if (mmhg <= NIBP_DEFLATE_END_MMHG) {
			break;
		}

		watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_NIBP);
	}

	/* Fin del desinflado controlado: bomba parada y válvula abierta (duty 0). La manga termina de vaciarse sola por
	 * la válvula NA; el vaciado no se verifica. */
	pump_set_duty(0);
	valve_set_duty(0);
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.valve_status = 0;
	k_mutex_unlock(&g_telemetry_mutex);
	const float deflate_s = (float)(k_uptime_get() - t_start) / 1000.0f;

	prs_flush();
	if (aborted) {
		nibp_control_emergency_stop();   /* duty 0, riel OFF y protección desarmada */
		return; /* sesión detenida / apagado: sin estimación */
	}

	if (deflate_s * 1000.0f >= (float)NIBP_DEFLATE_TIMEOUT_MS && !early_end &&
	    mmhg > NIBP_DEFLATE_END_MMHG) {
		LOG_WRN("NIBP: tope de %d s de desinflado alcanzado a %.0f mmHg",
			NIBP_DEFLATE_TIMEOUT_MS / 1000, (double)mmhg);
	}
	if (deflate_s > 1.0f && start_mmhg >= 0.0f) {
		cyc_m.v[NIBP_M_DEFLATE_RATE] = (start_mmhg - mmhg) / deflate_s;   /* métrica, solo informativa */
	}
	nibp_control_emergency_stop();   /* riel OFF y protección desarmada */

	nibp_est_result_t er;
	const nibp_est_status_t est = nibp_algo_estimate(&env, &est_params, &er);

	LOG_INF("NIBP: envolvente %u entradas%s, última tasa %.2f mmHg/s%s, huecos de muestra %u -> %s",
		(unsigned)env.count, env.overflow ? " (almacén lleno)" : "", (double)rate,
		fast_deflate ? " (desinflado rápido)" : "", (unsigned)idx_gaps, nibp_est_status_str(est));

	if (est == NIBP_EST_OK) {
		cycle_outcome = CYCLE_VALID;
		invalid_streak = 0;

		/* Un ciclo VÁLIDO da por terminadas las alarmas de la sección de presión (plan §4.8): 0x13, 0x16 y
		 * 0x14 (una lectura válida implica que la presión subió). */
		alarm_manager_clear(ALM_FALLA_ACTUADOR);
		alarm_manager_clear(ALM_SOBREPRESION);
		alarm_manager_clear(ALM_MANGA_PRESURIZADA);
		const float map_mmhg = er.map_mmhg;
		const float sbp_mmhg = er.sbp_mmhg;
		const float dbp_mmhg = er.dbp_mmhg;

		k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
		g_telemetry.map_mmhg = map_mmhg;
		g_telemetry.sbp_mmhg = sbp_mmhg;
		g_telemetry.dbp_mmhg = dbp_mmhg;
		k_mutex_unlock(&g_telemetry_mutex);

		LOG_INF("NIBP: MAP=%.1f SBP=%.1f DBP=%.1f mmHg", (double)map_mmhg, (double)sbp_mmhg,
			(double)dbp_mmhg);

		/* Próximo objetivo de inflado: última PAS válida + margen (PRS-1). */
		next_target_mmhg = CLAMP(sbp_mmhg + NIBP_INFLATE_PAS_MARGIN_MMHG, NIBP_INFLATE_MIN_MMHG,
					 NIBP_INFLATE_MAX_MMHG);

		/* 0x12: solo se limpia si la levantó NIBP (el ECG tiene su propia condición y su propia limpieza). */
		if (nibp_q_alarm) {
			alarm_manager_clear_src(ALM_MALA_CALIDAD, ALM_SRC_NIBP);
			nibp_q_alarm = false;
		}

		/* Histéresis (ALARM_HYST_BP_MMHG): se levanta al cruzar el umbral y solo se da por
		 * terminada cuando baja de (umbral - histéresis). */
		if (sbp_mmhg >= g_thresholds.sbp_high_mmhg) {
			alarm_manager_raise(ALM_SBP_ALTA);
		} else if (sbp_mmhg < g_thresholds.sbp_high_mmhg - ALARM_HYST_BP_MMHG) {
			alarm_manager_clear(ALM_SBP_ALTA);
		}
		/* 0x05 (hipotensión): PAS <= umbral; se da por terminada sobre umbral + histéresis. */
		if (sbp_mmhg <= g_thresholds.sbp_low_mmhg) {
			alarm_manager_raise(ALM_SBP_BAJA);
		} else if (sbp_mmhg > g_thresholds.sbp_low_mmhg + ALARM_HYST_BP_MMHG) {
			alarm_manager_clear(ALM_SBP_BAJA);
		}
		/* 0x04 (PAD alta): PAD >= umbral. */
		if (dbp_mmhg >= g_thresholds.dbp_high_mmhg) {
			alarm_manager_raise(ALM_DBP_ALTA);
		} else if (dbp_mmhg < g_thresholds.dbp_high_mmhg - ALARM_HYST_BP_MMHG) {
			alarm_manager_clear(ALM_DBP_ALTA);
		}

		/* Resultado online para compararlo con el offline (crítico: se sincroniza al instante). */
		sd_event(SDF_EVT_NIBP, 0, X10(map_mmhg), X10(sbp_mmhg), X10(dbp_mmhg), true);
	} else {
		cycle_outcome = CYCLE_INVALID;
		last_invalid_reason = (uint8_t)est;
		/* Lectura inválida: el motivo, el tamaño de la envolvente y los huecos de muestra quedan en la SD. */
		sd_event(SDF_EVT_NIBP_INVALID, (uint8_t)est, (int16_t)MIN((uint32_t)env.count, 32767U),
			 (int16_t)MIN(idx_gaps, 32767U), er.first_beat_high ? 1 : 0, false);
		/* Lectura INVÁLIDA: no hay valores por defecto. Si el primer latido ya superaba el 70 % de
		 * la amplitud máxima, el inflado quedó bajo: el siguiente ciclo sube NIBP_INFLATE_RAISE_MMHG. */
		if (er.first_beat_high) {
			next_target_mmhg = CLAMP(cycle_target_mmhg + NIBP_INFLATE_RAISE_MMHG,
						 NIBP_INFLATE_MIN_MMHG, NIBP_INFLATE_MAX_MMHG);
			LOG_WRN("NIBP: inflado bajo; el próximo ciclo infla hasta %.0f mmHg",
				(double)next_target_mmhg);
		}
		LOG_WRN("NIBP: lectura inválida (%s): posible mala calidad de señal",
			nibp_est_status_str(est));
		/* Calidad (§4.8): una inválida sola NO levanta alarma; tres seguidas levantan 0x12. Un ciclo en que la
		 * presión ni siquiera subió no es un problema de calidad de señal: lo informa la alarma 0x14. */
		if (!cycle_pressure_never_rose() && invalid_streak < UINT8_MAX) {
			invalid_streak++;
		}
		if (invalid_streak >= NIBP_QUALITY_ALARM_STREAK && !nibp_q_alarm) {
			nibp_q_alarm = true;
			alarm_manager_raise_src(ALM_MALA_CALIDAD, ALM_SRC_NIBP);
		}
	}
}

/* ------------------------------------------------------------------------
 *  Ciclo completo (SAADC a ECG+NIBP -> auto-cero -> inflado -> retención -> desinflado -> SAADC a solo ECG).
 *  Lo llama nibp_try_cycle().
 * ------------------------------------------------------------------------ */
/* Parámetros del Modo Técnico (g_tech, nvs_thresholds.c) vigentes para ESTE ciclo: recta del sensor y umbrales
 * del método oscilométrico. Un cambio hecho durante un ciclo vale desde el siguiente. La polaridad de la válvula
 * la aplica run_autozero_phase() (con el riel apagado) y el intervalo, el planificador. */
static void cycle_load_tech_params(void)
{
	mv_per_mmhg = nvs_tech_mv_per_mmhg();
	mmhg_per_code = ADC_MV_PER_CODE / mv_per_mmhg;
	cal_zero_mv = g_tech.cal_zero_mv;
	est_params.sbp_ratio = g_tech.sbp_ratio_pct / 100.0f;
	est_params.dbp_ratio = g_tech.dbp_ratio_pct / 100.0f;
	LOG_INF("NIBP: recta del sensor %.4f mV/mmHg, umbrales PAS %.0f %% / PAD %.0f %%, válvula %s",
		(double)mv_per_mmhg, (double)g_tech.sbp_ratio_pct, (double)g_tech.dbp_ratio_pct,
		(g_tech.valve_inverted != 0.0f) ? "invertida" : "normal");
}

/* El ciclo sigue en marcha: ningún corte lo detuvo y el estado sigue siendo Adquisición NIBP. Sin estado de
 * Falla (§4.8), un corte no cambia el estado: lo dice cycle_faulted. */
static bool cycle_running(void)
{
	return !cycle_faulted && state_machine_get() == SYS_STATE_NIBP_ACQUISITION;
}

/* Slow_Telemetry[19] bits 6 y 7. Al empezar el ciclo sube «midiendo» y no se toca «último válido»; al terminar,
 * «midiendo» baja y «último válido» toma el resultado en la misma actualización (el Nodo lo lee en el flanco de
 * bajada). Una notificación inmediata evita esperar al siguiente segundo. */
static void publish_measuring(bool measuring, bool last_valid)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.nibp_measuring = measuring;
	if (!measuring) {
		g_telemetry.nibp_last_valid = last_valid;
	}
	k_mutex_unlock(&g_telemetry_mutex);
	ble_gatt_request_slow_telemetry();
}

static uint8_t cycle_kind = SDF_RUN_SLOT;   /* SDF_RUN_*: qué pidió el planificador (lo fija sched_run) */

static cycle_outcome_t nibp_run_cycle(void)
{
	cycle_outcome = CYCLE_ABORTED;
	cycle_faulted = false;
	last_abort_reason = SDF_ABORT_STOP;
	cycle_inflated = false;
	cycle_act_fault = false;
	cycle_peak_mmhg = 0.0f;
	cycle_peak_filt = 0.0f;
	cycle_phase = SDF_PHASE_NONE;
	cycle_t0_ms = k_uptime_get();
	nibp_metrics_clear(&cyc_m);
	cyc_m.v[NIBP_M_PACK_V] = cycle_pack_v;

	/* Habilita los canales de presión del SAADC (modo ECG + NIBP). El cambio se aplica al inicio del
	 * siguiente buffer, sin perder muestras de ECG. */
	int rc = saadc_stream_set_nibp(true, NIBP_MODE_SWITCH_WAIT_MS);

	if (rc != 0) {
		LOG_ERR("NIBP: el SAADC no pasó a modo ECG+NIBP (rc=%d): ciclo omitido", rc);
		last_skip_reason = SDF_SKIP_SAADC;
		sd_event(SDF_EVT_CYCLE_SKIPPED, SDF_SKIP_SAADC, X100(cycle_pack_v), (int16_t)state_machine_get(),
			 (int16_t)rc, false);
		(void)saadc_stream_set_nibp(false, NIBP_MODE_SWITCH_WAIT_MS);
		return CYCLE_SKIPPED;
	}

	/* La sesión pudo detenerse mientras se esperaba el cambio de modo. */
	if (state_machine_get() != SYS_STATE_ECG_ACQUISITION) {
		(void)saadc_stream_set_nibp(false, NIBP_MODE_SWITCH_WAIT_MS);
		return CYCLE_ABORTED;
	}

	state_machine_set(SYS_STATE_NIBP_ACQUISITION);
	cycle_load_tech_params();
	cycle_target_mmhg = next_target_mmhg;
	sd_event(SDF_EVT_CYCLE_START, cycle_kind, X10(cycle_target_mmhg), X100(cycle_pack_v), 0, false);
	publish_measuring(true, false);

	/* Auto-cero con los actuadores apagados: el cero medido se usa siempre (false = sesión detenida o sin muestras). */
	const bool zero_ok = run_autozero_phase();

	if (zero_ok && cycle_running()) {
		run_inflate_phase();
	}
	if (zero_ok && cycle_running()) {
		run_hold_phase();       /* retención: solo el asentamiento tras parar la bomba */
	}
	if (zero_ok && cycle_running()) {
		run_deflate_phase();    /* desinflado controlado + estimación */
	}

	/* Tras un corte el estado sigue en NIBP (no hay estado de Falla): se vuelve a adquisición
	 * ECG para no quedar trabado en NIBP y el planificador sigue con el slot siguiente. Si la sesión se
	 * detuvo (Reposo/Apagado Seguro) el estado no es de NIBP y no se toca. */
	const system_state_t end_st = state_machine_get();

	if (end_st == SYS_STATE_NIBP_ACQUISITION || end_st == SYS_STATE_NIBP_DEFLATE) {
		state_machine_set(SYS_STATE_ECG_ACQUISITION);
	}

	/* Fin de ciclo, venga de donde venga (normal, abort, falla o parada): bomba y válvula a duty 0 y
	 * riel OFF. Cubre la carrera en que el estado cambió justo tras el último chequeo de abort de una
	 * fase y esa fase no llegó a apagar el riel. */
	nibp_control_emergency_stop();

	/* Vuelve a solo-ECG (buffers de 200 ms) también tras un corte. */
	(void)saadc_stream_set_nibp(false, NIBP_MODE_SWITCH_WAIT_MS);

	/* ÚNICA comprobación sobre los actuadores, y con el ciclo YA terminado: si la medición se completó (llegó a
	 * la estimación) y en el inflado la presión nunca subió, hubo una falla del sistema de actuación (como si la
	 * válvula hubiera estado abierta). Se informa: alarma 0x14, evento en la SD y resultado del intento. Un ciclo
	 * en que la presión sí subió da por terminada la alarma. */
	if (!cycle_faulted && cycle_outcome != CYCLE_ABORTED) {
		if (cycle_pressure_never_rose()) {
			cycle_act_fault = true;
			LOG_ERR("NIBP: FALLA DEL SISTEMA DE ACTUACIÓN: la presión no subió (máxima %.1f mmHg, se esperaban "
				"al menos %.0f; objetivo %.0f)", (double)cycle_peak_mmhg,
				(double)NIBP_ACT_FAULT_MIN_RISE_MMHG, (double)cycle_target_mmhg);
			if (stats.faults[NIBP_FAULT_PUMP_NO_ADVANCE] < UINT16_MAX) {
				stats.faults[NIBP_FAULT_PUMP_NO_ADVANCE]++;
			}
			sd_event(SDF_EVT_FAULT, (uint8_t)NIBP_FAULT_PUMP_NO_ADVANCE, X100(cycle_peak_mmhg),
				 X100(NIBP_ACT_FAULT_MIN_RISE_MMHG), X10(cycle_target_mmhg), true);
			alarm_manager_raise(ALM_FALLA_ACTUADOR);
		} else {
			alarm_manager_clear(ALM_FALLA_ACTUADOR);
		}
	}

	/* Cierre del ciclo en la SD: lo que quedaba del último grupo, la marca de fin (el hilo SD escribe la trama
	 * parcial con su n), las métricas del ciclo (2 registros; NAN = no medida) y el fin con su resultado. */
	cycle_phase = SDF_PHASE_NONE;
	publish_measuring(false, cycle_outcome == CYCLE_VALID);   /* flanco de bajada: bit 7 = último ciclo válido */
	prs_flush();
	(void)storage_put_pressure_end();
	sd_event(SDF_EVT_METRICS, 0, X100(cyc_m.v[NIBP_M_INFLATE_RATE]), X100(cyc_m.v[NIBP_M_LEAK]),
		 X10(cyc_m.v[NIBP_M_VENT_S]), false);
	sd_event(SDF_EVT_METRICS, 1, X100(cyc_m.v[NIBP_M_DEFLATE_RATE]), X100(cyc_m.v[NIBP_M_ZERO]),
		 X100(cyc_m.v[NIBP_M_PACK_V]), false);
	sd_event(SDF_EVT_CYCLE_END, (uint8_t)cycle_outcome, cycle_elapsed_ds(), X100(cyc_m.v[NIBP_M_DEFLATE_RATE]),
		 X10(cycle_target_mmhg), false);

	return cycle_outcome;
}

/* ------------------------------------------------------------------------
 *  Planificador (paso 10, plan §3.2 "t = 0" y §4.2)
 * ------------------------------------------------------------------------ */
static nibp_sched_cfg_t sched_cfg = {   /* day_period_min sigue al Modo Técnico (sched_apply_period) */
	.day_start_hour = NIBP_DAY_START_HOUR,
	.day_end_hour = NIBP_DAY_END_HOUR,
	.day_period_min = NIBP_PERIOD_DAY_MIN,
	.night_period_min = NIBP_PERIOD_NIGHT_MIN,
};

static nibp_sched_policy_t sched_pol = {   /* unsynced_period_s sigue al intervalo de día */
	.start_delay_s = NIBP_START_DELAY_S,
#ifdef CONFIG_HOLTER_TEST
	.retry_delay_s = HOLTER_TEST_NIBP_RETRY_DELAY_S,   /* solo para ciclos omitidos (ver SCHED_SKIP_RETRY_ANY) */
#else
	.retry_delay_s = NIBP_RETRY_DELAY_S,
#endif
	.late_max_s = NIBP_SLOT_LATE_MAX_S,
#ifdef CONFIG_HOLTER_TEST
	.unsynced_period_s = HOLTER_TEST_NIBP_PERIOD_S,   /* build de prueba: 1:00, 5:30 y 11:00 (app_config.h) */
#else
	.unsynced_period_s = NIBP_PERIOD_DAY_MIN * 60U,
#endif
};

/* ¿El planificador usa el calendario del RTC? En el build de prueba NUNCA: periodo fijo desde el inicio de la
 * sesión, para que las mediciones caigan en minutos conocidos del protocolo aunque la hora esté programada. */
static bool sched_use_rtc(void)
{
#ifdef CONFIG_HOLTER_TEST
	return false;
#else
	return rtc_time_programmed();
#endif
}

/* Reintentos (S4). El build de prueba no reintenta lecturas inválidas: un reintento metería un ciclo fuera del
 * cronograma y el resultado de cada fase es el que salió. Sí reintenta UNA vez, a los 30 s, cualquier ciclo OMITIDO
 * por algo pasajero (SCHED_SKIP_RETRY_ANY), para que una falla de lectura de batería no deje una fase sin presión. */
#ifdef CONFIG_HOLTER_TEST
#define SCHED_RETRIES_ENABLED 0
#define SCHED_SKIP_RETRY_ANY  1
#else
#define SCHED_RETRIES_ENABLED 1
#define SCHED_SKIP_RETRY_ANY  0
#endif

static nibp_sched_state_t sched;
static int64_t session_t0_ms;        /* uptime al inicio de la sesión planificada */

/* Intervalo de día vigente (Modo Técnico, g_tech.nibp_period_min): lo copia al calendario y, sin hora en el RTC,
 * al periodo fijo. true si cambió. nvs_thresholds.c ya validó el valor (divide a una hora, >= 5 min); se vuelve a
 * comprobar porque de eso depende el calendario. El build de prueba conserva su periodo fijo propio. */
static bool sched_apply_period(void)
{
	const uint32_t min = (uint32_t)g_tech.nibp_period_min;

	if (min == sched_cfg.day_period_min || min < NIBP_PERIOD_MIN_ALLOWED || min > 60U || (60U % min) != 0U) {
		return false;
	}
	sched_cfg.day_period_min = (uint16_t)min;
#ifndef CONFIG_HOLTER_TEST
	sched_pol.unsynced_period_s = min * 60U;
#endif
	return true;
}

/* Base de tiempo: con la hora programada, el epoch ingenuo del RTC (el calendario manda); sin ella, el
 * reloj monótono (periodo fijo desde el inicio, plan §4.2). */
static uint32_t sched_now_s(bool synced)
{
	return synced ? rtc_time_now_unix() : (uint32_t)(k_uptime_get() / 1000);
}

static uint32_t session_elapsed_s(void)
{
	return (uint32_t)((k_uptime_get() - session_t0_ms) / 1000);
}

static void sched_log_next(void)
{
	const uint32_t now = sched_now_s(sched.synced);
	const uint32_t ev = nibp_sched_next_event(&sched, &sched_cfg, &sched_pol, now);

	LOG_INF("NIBP: próxima medición en %u s (%s)", (unsigned)((ev > now) ? (ev - now) : 0U),
		sched.synced ? "slot del RTC" : "periodo fijo, sin hora programada");
}

static void sched_session_begin(void)
{
	const bool synced = sched_use_rtc();

	(void)sched_apply_period();
	session_t0_ms = k_uptime_get();
	nibp_sched_begin(&sched, &sched_cfg, &sched_pol, sched_now_s(synced), synced);
	memset(&stats, 0, sizeof(stats));
	/* Sesión nueva: sin racha de inválidas y sin ninguna alarma de NIBP propia (alarm_manager_reset() ya las
	 * borró, plan §7). */
	invalid_streak = 0;
	nibp_q_alarm = false;
	next_target_mmhg = NIBP_INFLATE_FIRST_TARGET_MMHG;   /* PRS-1: la primera lectura de la sesión */
	LOG_INF("NIBP: planificador iniciado (%s): medición de arranque a los %d s, luego cada %u min de día "
		"(%u slots/día)", synced ? "con hora del RTC" : "SIN hora en el RTC: periodo fijo", NIBP_START_DELAY_S,
		(unsigned)sched_cfg.day_period_min, (unsigned)nibp_sched_slots_per_day(&sched_cfg));
	sched_log_next();
}

static void sched_session_end(void)
{
	nibp_sched_end(&sched);
	next_target_mmhg = NIBP_INFLATE_FIRST_TARGET_MMHG;   /* la próxima sesión vuelve a la primera lectura */
	LOG_INF("NIBP: planificador detenido (válidas %u/%u de día, %u/%u de noche, omitidas por guarda %u, "
		"por tiempo %u, abortadas %u, de ellas de seguridad %u)",
		(unsigned)stats.day_valid, (unsigned)stats.day_total, (unsigned)stats.night_valid,
		(unsigned)stats.night_total, (unsigned)stats.skipped_guard, (unsigned)sched.n_skipped,
		(unsigned)stats.aborted, (unsigned)stats.safety_aborts);
}

/* Antes del ciclo solo se exige el estado Adquisición ECG (hay una sesión en curso y no se está apagando). La
 * batería NO es una guarda: se pide una lectura (queda como métrica del ciclo, y es la que evalúa la alarma 0x11
 * y el Apagado Seguro, que no cambian), pero el ciclo se hace igual si la lectura falla, es vieja o el pack está
 * bajo. Si se omite, queda el motivo en el log y en la SD (evento «ciclo omitido»). */
static cycle_outcome_t skip_cycle(uint8_t reason, float pack_v, int rc)
{
	last_skip_reason = reason;
	sd_event(SDF_EVT_CYCLE_SKIPPED, reason, X100(pack_v), (int16_t)state_machine_get(), (int16_t)rc, false);
	return CYCLE_SKIPPED;
}

static cycle_outcome_t nibp_try_cycle(const char *label)
{
	const system_state_t st = state_machine_get();

	if (st != SYS_STATE_ECG_ACQUISITION) {
		LOG_WRN("NIBP: %s omitido: el estado %d no es adquisición ECG", label, (int)st);
		return skip_cycle(SDF_SKIP_STATE, NAN, 0);
	}

	/* Lectura de batería bajo demanda: el hilo NIBP no toca el bus I2C, se la pide al servicio. Tarda ~1 s
	 * (asentamiento del divisor, BATTERY_SETTLE_MS): el hilo pide un plazo al supervisor para esperarla y lo
	 * cierra al volver (eso también marca latido). Pase lo que pase con la lectura, el ciclo se hace. */
	watchdog_checkpoint_grace(WATCHDOG_CHECKPOINT_NIBP, NIBP_BATT_REQUEST_TIMEOUT_MS + 1000U);
	const int rc = battery_monitor_request_now(K_MSEC(NIBP_BATT_REQUEST_TIMEOUT_MS));

	watchdog_checkpoint_grace(WATCHDOG_CHECKPOINT_NIBP, 0U);

	const float pack_v = battery_monitor_last_pack_v(NIBP_BATT_MAX_AGE_MS);   /* NAN si no hay lectura reciente */

	if (isnan(pack_v)) {
		LOG_WRN("NIBP: %s sin lectura de batería (rc=%d): se mide igual", label, rc);
	}

	/* La lectura de batería pudo disparar el Apagado Seguro, o la sesión pudo detenerse mientras tanto. */
	if (state_machine_get() != SYS_STATE_ECG_ACQUISITION) {
		LOG_WRN("NIBP: %s omitido: el estado cambió durante la lectura de batería", label);
		return skip_cycle(SDF_SKIP_STATE_CHANGED, pack_v, 0);
	}

	cycle_pack_v = pack_v;   /* métrica del ciclo (tensión del pack antes de inflar; NAN si no se leyó) */
	LOG_INF("NIBP: %s: inicia el ciclo (pack %.2f V)", label, (double)pack_v);
	return nibp_run_cycle();
}

/* Resultado del intento para el Nodo (Slow_Telemetry[36-39]): así el cuidador ve también una medición que NO
 * se pudo hacer (además del log y de la SD). */
static void publish_result(uint8_t result, uint8_t reason)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.nibp_result = result;
	g_telemetry.nibp_reason = reason;
	g_telemetry.nibp_seq++;
	k_mutex_unlock(&g_telemetry_mutex);
	ble_gatt_request_slow_telemetry();
}

/* Segundos hasta la próxima medición planificada (Slow_Telemetry[40-41]); 0xFFFF sin sesión planificada. */
static void publish_next(void)
{
	uint16_t v = 0xFFFFU;

	if (sched.active) {
		const uint32_t now = sched_now_s(sched.synced);
		const uint32_t ev = nibp_sched_next_event(&sched, &sched_cfg, &sched_pol, now);

		v = (uint16_t)MIN((ev > now) ? (ev - now) : 0U, 0xFFFEU);
	}
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.nibp_next_s = v;
	k_mutex_unlock(&g_telemetry_mutex);
}

/* Ejecuta lo que el planificador entregó y actualiza contadores y reintento (S4). */
static void sched_run(nibp_sched_run_t run)
{
	const bool day = !sched.synced || nibp_sched_is_day(&sched_cfg, sched_now_s(true));
	const char *label = (run == NIBP_SCHED_RUN_START) ? "medición de arranque" :
			    (run == NIBP_SCHED_RUN_RETRY) ? "reintento" : "slot";

	cycle_kind = (run == NIBP_SCHED_RUN_START) ? SDF_RUN_START :
		     (run == NIBP_SCHED_RUN_RETRY) ? SDF_RUN_RETRY : SDF_RUN_SLOT;

	if (run == NIBP_SCHED_RUN_SLOT) {
		if (day) {
			stats.day_total++;
		} else {
			stats.night_total++;
		}
	} else if (run == NIBP_SCHED_RUN_RETRY) {
		stats.retries++;
	}

	const cycle_outcome_t out = nibp_try_cycle(label);

	switch (out) {
	case CYCLE_VALID:
		publish_result(NIBP_RES_VALID, 0);
		/* El reintento cuenta como válida del slot que lo originó (ya contado en el total). */
		if (run != NIBP_SCHED_RUN_START) {
			if (day) {
				stats.day_valid++;
			} else {
				stats.night_valid++;
			}
		}
		break;
	case CYCLE_INVALID:
		/* El ciclo se completó sin lectura. Si además la presión no subió, el Nodo lo dice como falla del
		 * sistema de actuación (y la medición se reintenta como cualquier inválida). */
		if (cycle_act_fault) {
			publish_result(NIBP_RES_ACT_FAULT, last_invalid_reason);
		} else {
			publish_result(NIBP_RES_INVALID, last_invalid_reason);
		}
		/* Un solo reintento, solo de día (S4): no se reintenta un reintento. La medición de ARRANQUE se
		 * reintenta también de noche: es la primera presión de la sesión. */
		if (SCHED_RETRIES_ENABLED && (run == NIBP_SCHED_RUN_START ?
		    nibp_sched_request_retry_any(&sched, &sched_pol, sched_now_s(sched.synced)) :
		    (run != NIBP_SCHED_RUN_RETRY &&
		     nibp_sched_request_retry(&sched, &sched_cfg, &sched_pol, sched_now_s(sched.synced))))) {
			LOG_INF("NIBP: lectura inválida: se reintenta en %d s", NIBP_RETRY_DELAY_S);
		}
		break;
	case CYCLE_ABORTED:
		if (state_machine_get() != SYS_STATE_REPOSO) {   /* una parada de sesión no es una falla */
			stats.aborted++;
			if (last_abort_reason != SDF_ABORT_STOP) {
				publish_result(NIBP_RES_ABORTED, last_abort_reason);
			}
		}
		break;
	case CYCLE_SKIPPED:
	default:
		stats.skipped_guard++;
		if (state_machine_get() != SYS_STATE_REPOSO) {
			publish_result(NIBP_RES_SKIPPED, last_skip_reason);
		}
		/* Medición de arranque omitida por algo pasajero (SAADC, cambio de estado): un reintento en
		 * NIBP_RETRY_DELAY_S en vez de esperar al próximo slot. */
		if (((SCHED_RETRIES_ENABLED && run == NIBP_SCHED_RUN_START) ||
		     (SCHED_SKIP_RETRY_ANY && run != NIBP_SCHED_RUN_RETRY)) &&
		    state_machine_get() == SYS_STATE_ECG_ACQUISITION &&
		    nibp_sched_request_retry_any(&sched, &sched_pol, sched_now_s(sched.synced))) {
			LOG_INF("NIBP: %s omitido: se reintenta en %u s", label, (unsigned)sched_pol.retry_delay_s);
		}
		break;
	}
	publish_next();

	if (sched.active) {
		sched_log_next();
	}
}

static void nibp_control_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_NIBP);

		/* Se despierta cada NIBP_SCHED_POLL_MS o al instante por un abort/parada. */
		(void)k_sem_take(&nibp_wake_sem, K_MSEC(NIBP_SCHED_POLL_MS));

		const system_state_t st = state_machine_get();

		if (st == SYS_STATE_REPOSO) {
			if (sched.active) {
				sched_session_end();
				publish_next();   /* sin sesión: 0xFFFF */
			}
			continue;
		}

		if (!sched.active) {
			/* Sesión nueva: se planifica al verla en Adquisición ECG. Falla/Apagado sin sesión
			 * planificada no abren una. */
			if (st != SYS_STATE_ECG_ACQUISITION) {
				continue;
			}
			sched_session_begin();
		}

		/* La hora quedó programada (o dejó de estarlo) después del inicio: se cambia de base de
		 * tiempo sin repetir la medición de arranque ni perder el tiempo ya transcurrido. */
		const bool synced = sched_use_rtc();

		if (synced != sched.synced) {
			nibp_sched_rebase(&sched, &sched_cfg, &sched_pol, sched_now_s(synced), synced,
					  session_elapsed_s());
			LOG_INF("NIBP: base de tiempo del planificador -> %s",
				synced ? "hora del RTC" : "reloj interno (periodo fijo)");
			sched_log_next();
		}

		/* El intervalo de día cambió desde el Modo Técnico: vale desde ya, sin repetir la medición de arranque
		 * (los slots ya vencidos con el intervalo nuevo se dan por atendidos). */
		if (sched_apply_period()) {
			nibp_sched_rebase(&sched, &sched_cfg, &sched_pol, sched_now_s(sched.synced), sched.synced,
					  session_elapsed_s());
			LOG_INF("NIBP: intervalo de presión de día -> %u min", (unsigned)sched_cfg.day_period_min);
			sched_log_next();
		}

		const nibp_sched_run_t run = nibp_sched_poll(&sched, &sched_cfg, &sched_pol,
							     sched_now_s(sched.synced));

		if (run != NIBP_SCHED_NONE) {
			sched_run(run);
		}
		publish_next();
	}
}

void nibp_control_get_stats(nibp_cycle_stats_t *out)
{
	*out = stats;
	out->skipped_late = (uint16_t)sched.n_skipped;
}

/* El calendario exige que cada periodo divida a una hora y que las horas de cambio de régimen sean
 * frontera de ambos periodos (nibp_sched.h); la medición de arranque y la guarda de 60 s deben pasar
 * la estabilización del ECG; un slot atrasado no puede alcanzar al siguiente. */
BUILD_ASSERT(NIBP_DAY_START_HOUR < NIBP_DAY_END_HOUR && NIBP_DAY_END_HOUR <= 24,
	     "horas del régimen diurno inválidas");
BUILD_ASSERT(NIBP_PERIOD_DAY_MIN > 0 && (60 % NIBP_PERIOD_DAY_MIN) == 0, "el periodo diurno debe dividir a una hora");
BUILD_ASSERT(NIBP_PERIOD_NIGHT_MIN > 0 && (60 % NIBP_PERIOD_NIGHT_MIN) == 0,
	     "el periodo nocturno debe dividir a una hora");
BUILD_ASSERT(NIBP_START_DELAY_S * 1000 > ECG_SETTLE_MS, "la medición de arranque debe caer tras la estabilización del ECG");
#ifdef CONFIG_HOLTER_TEST
BUILD_ASSERT(HOLTER_TEST_NIBP_PERIOD_S > NIBP_START_DELAY_S + NIBP_SLOT_LATE_MAX_S,
	     "build de prueba: el primer slot debe caer después de la medición de arranque");
/* Un ciclo omitido y reintentado (peor caso: inflado + desinflado al tope + ~20 s de auto-cero, retención y vaciado)
 * debe terminar antes del slot siguiente. */
BUILD_ASSERT(NIBP_START_DELAY_S + HOLTER_TEST_NIBP_RETRY_DELAY_S +
	     (NIBP_INFLATE_TIMEOUT_MS + NIBP_DEFLATE_TIMEOUT_MS) / 1000 + 20 <= HOLTER_TEST_NIBP_PERIOD_S,
	     "build de prueba: el reintento de un ciclo omitido no cabe antes del slot siguiente");
#endif
BUILD_ASSERT(NIBP_SLOT_LATE_MAX_S > 0 && NIBP_SLOT_LATE_MAX_S < NIBP_PERIOD_DAY_MIN * 60,
	     "NIBP_SLOT_LATE_MAX_S debe ser menor que el periodo");
BUILD_ASSERT(NIBP_RETRY_DELAY_S < NIBP_PERIOD_DAY_MIN * 60, "el reintento debe vencer antes del slot siguiente");

void nibp_control_init(void)
{
	nibp_hw_rail_off();   /* el riel nunca queda encendido fuera de un ciclo */

	if (!nibp_hw_pwm_ready()) {
		LOG_ERR("Dispositivo PWM no disponible");
		return;
	}
	actuators_off();
	/* Polaridad del pin de la válvula guardada en flash (Modo Técnico): nibp_hw_safe_init() corrió antes de leer
	 * la NVS y dejó la de fábrica. Riel apagado: la válvula no tiene energía, solo cambia el nivel de reposo. */
	(void)nibp_hw_valve_set_inverted(g_tech.valve_inverted != 0.0f);

	k_thread_create(&nibp_tid, nibp_stack, NIBP_STACK_SIZE,
			nibp_control_thread, NULL, NULL, NULL,
			PRIO_NIBP_CONTROL_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&nibp_tid, "nibp_control");

	LOG_INF("NIBP: hilo de control inicializado");
}

#else /* !CONFIG_HOLTER_ENABLE_NIBP : stub inactivo */

void nibp_control_init(void)
{
	LOG_INF("NIBP: seccion de presion INACTIVA (CONFIG_HOLTER_ENABLE_NIBP=n): "
		"sin hilo, sin PWM de bomba/valvula, pines de bomba/valvula/buck-boost sin salida");
}

void nibp_control_emergency_stop(void)
{
	/* Nada que detener: bomba y válvula no tienen pin con salida. */
}

void nibp_control_get_stats(nibp_cycle_stats_t *out)
{
	memset(out, 0, sizeof(*out));
}

#endif /* CONFIG_HOLTER_ENABLE_NIBP */
