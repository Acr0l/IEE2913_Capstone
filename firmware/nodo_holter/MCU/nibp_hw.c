/* ============================================================================
 *  nibp_hw.c — Riel de actuadores (P0.09), estado seguro de arranque, PWM0 de bomba y PWM2 de válvula (con
 *  arranque suave de la bomba), protección por hardware (COMP + PPI + GPIOTE, paso 5) y
 *  temporizador de seguridad de 180 s + corte de bajo nivel (paso 6) de la sección de presión.
 *  Ver nibp_hw.h. Con CONFIG_HOLTER_ENABLE_NIBP=n compila solo un stub.
 * ============================================================================ */
#include "nibp_hw.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>

LOG_MODULE_REGISTER(nibp_hw, LOG_LEVEL_INF);

#if defined(CONFIG_HOLTER_ENABLE_NIBP)

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/sys/atomic.h>
#include <hal/nrf_gpio.h>

/* Protección por hardware (paso 5) y temporizador de seguridad (paso 6): HAL de bajo nivel
 * (nrfx), sin pasar por un driver/subsistema de Zephyr, en línea con el resto del módulo y con
 * saadc_stream.c (que hace lo mismo con SAADC/TIMER3/PPI). El COMP se maneja por REGISTROS
 * con las macros del MDK (COMP_*): los nombres de la HAL nrf_comp.h cambian entre versiones de nrfx
 * (en nrfx 4.x ya no existen NRF_COMP_REF_Int2V4, NRF_COMP_SHORT_*_STOP_MASK ni, en el nRF52840,
 * ISOURCE), los del MDK no. El GPIOTE usa la HAL nrf_gpiote.h (nombres verificados contra nrfx 4.0.1). */
#include <hal/nrf_gpiote.h>
#include <helpers/nrfx_gppi.h>
#include <nrfx.h>  /* arrastra nrf.h (MDK): NRF_COMP / NRF_GPIOTE y los COMP_*; <nrf.h> directo no está en el include path de NCS 3.4 */

/* Riel de actuadores: nodo "nibp_rail_en" (P0.09, activo en alto) de holter_common.dtsi. */
static const struct gpio_dt_spec rail_en = GPIO_DT_SPEC_GET(DT_ALIAS(nibp_rail_en), gpios);

/* Bomba (P1.11) en PWM0 canal 0 y válvula (P0.10) en PWM2 canal 0: periféricos distintos para que cada una
 * tenga su portadora (los canales de un mismo PWM comparten periodo). Ver NIBP_PUMP_PWM_HZ / NIBP_VALVE_PWM_HZ. */
static const struct device *const pump_pwm_dev = DEVICE_DT_GET(DT_NODELABEL(pwm0));
static const struct device *const valve_pwm_dev = DEVICE_DT_GET(DT_NODELABEL(pwm2));

/* Polaridad del pin de la válvula (S~). Arranca en el valor por defecto (NIBP_VALVE_PWM_INVERTED) y la cambia
 * nibp_hw_valve_set_inverted() con el riel apagado. La leen también los cortes desde ISR (nibp_hw_cut): es un
 * solo byte, la lectura es atómica. */
static volatile bool valve_inverted = (NIBP_VALVE_PWM_INVERTED != 0);

/* Nivel de S~ con la válvula ABIERTA (sin energía) y flags del PWM, según la polaridad vigente. */
#define VALVE_OPEN_LEVEL   (valve_inverted ? 1U : 0U)
#define VALVE_PWM_FLAGS    (valve_inverted ? PWM_POLARITY_INVERTED : PWM_POLARITY_NORMAL)

#define PWM_CH_PUMP    0
#define PWM_CH_VALVE   1   /* id lógico del actuador (en PWM2 es el canal 0) */
#define PUMP_PERIOD_NS   (1000000000U / NIBP_PUMP_PWM_HZ)
#define VALVE_PERIOD_NS  (1000000000U / NIBP_VALVE_PWM_HZ)
/* El PWM del nRF52840 cuenta a 125 kHz como mínimo con 15 bits: periodo máximo ~262 ms (>= 3,8 Hz). */
BUILD_ASSERT(NIBP_VALVE_PWM_HZ >= 4 && NIBP_PUMP_PWM_HZ >= 4 && NIBP_PUMP_PWM_HZ <= 100000,
	     "portadora PWM fuera del rango del periférico");

/* La válvula DEBE abrirse sola al perder la energía (riel OFF = fail-safe). */
BUILD_ASSERT(NIBP_VALVE_ENERGIZED_SEALS == 1,
	     "Valvula NA (normalmente abierta): energizada = sellada. Con 0 quedaria sellada ante cualquier perdida del riel");
BUILD_ASSERT(NIBP_PUMP_RAMP_STEPS >= 2, "la rampa necesita al menos 2 escalones");
BUILD_ASSERT(NIBP_PUMP_START_DUTY_PCT > 0 && NIBP_PUMP_START_DUTY_PCT <= NIBP_PUMP_RUN_DUTY_PCT &&
	     NIBP_PUMP_RUN_DUTY_PCT <= 100, "duty de rampa fuera de 0 < inicio <= regimen <= 100");

static atomic_t rail_state;   /* 1 = riel encendido por firmware */

/* Estado del PWM; todo bajo pwm_lock (solo contexto de hilo). */
static K_MUTEX_DEFINE(pwm_lock);
static uint8_t pump_duty;          /* % actual de la bomba */
static uint8_t valve_seal;         /* % SELLADO actual de la válvula (= duty, ver BUILD_ASSERT) */
static bool    ramp_active;
static int64_t ramp_t0_ms;

/* ----------------------------------------------------------------------------------------------
 *  Protección por hardware (COMP + PPI + GPIOTE, paso 5) y temporizador de seguridad (paso 6).
 *  Nada de esto usa pwm_lock ni ningún otro mutex: el corte real (GPIOTE CLR sobre el riel) lo
 *  hace el PPI sin CPU, y tanto la ISR del COMP como el callback del k_timer solo escriben un
 *  flag atómico (cut_pending/cut_reason), consumido una sola vez por nibp_hw_cut_pending().
 * -------------------------------------------------------------------------------------------- */
static nrfx_gppi_handle_t comp_gpiote_ppi;        /* COMP.EVENTS_UP -> GPIOTE.TASKS_CLR[canal] */
static uint32_t gpiote_clr_task_addr;             /* dirección de GPIOTE.TASKS_CLR[canal] (para el disparo por SW) */
static bool overpressure_inited;                  /* COMP+PPI configurados (una vez, al boot); GPIOTE en cada arm() */
static atomic_t cut_pending;                      /* 1 = corte de bajo nivel sin notificar aún */
static bool gpiote_ch_ours;                       /* el canal NIBP_COMP_GPIOTE_CH lo configuramos nosotros (arm) y aún no lo soltamos (disarm) */
static uint32_t comp_trip_mv;                     /* disparo real del COMP fijado por el último arm(), mV */

/* Referencias internas del COMP, de menor a mayor: con la más baja que alcanza el disparo el escalón (V_ref / 64)
 * es el más fino. Macros del MDK (no dependen de la versión de nrfx). */
static const struct {
	uint32_t refsel;
	uint32_t mv;
} comp_refs[] = {
	{ COMP_REFSEL_REFSEL_Int1V2, 1200U },
	{ COMP_REFSEL_REFSEL_Int1V8, 1800U },
	{ COMP_REFSEL_REFSEL_Int2V4, 2400U },
};

/* Fija REFSEL y TH para que el COMP dispare (EVENTS_UP) en la primera tensión EN o SOBRE trip_mv:
 *     V_up = (THUP + 1) / 64 x V_ref   ->   THUP = ceil(trip_mv x 64 / V_ref) - 1
 * THDOWN queda NIBP_COMP_HYST_STEPS escalones más abajo. Llamar con el COMP deshabilitado. */
static void comp_set_trip(uint32_t trip_mv)
{
	size_t r = ARRAY_SIZE(comp_refs) - 1U;

	for (size_t i = 0; i < ARRAY_SIZE(comp_refs); i++) {
		if (trip_mv <= comp_refs[i].mv) {
			r = i;
			break;
		}
	}

	const uint32_t ref_mv = comp_refs[r].mv;
	uint32_t steps = (trip_mv * 64U + ref_mv - 1U) / ref_mv;   /* ceil: escalones de V_ref / 64 */

	steps = CLAMP(steps, (uint32_t)NIBP_COMP_HYST_STEPS + 1U, 64U);

	const uint32_t thup = steps - 1U;
	const uint32_t thdown = thup - (uint32_t)NIBP_COMP_HYST_STEPS;

	NRF_COMP->REFSEL = comp_refs[r].refsel << COMP_REFSEL_REFSEL_Pos;
	NRF_COMP->TH = (thup << COMP_TH_THUP_Pos) | (thdown << COMP_TH_THDOWN_Pos);
	comp_trip_mv = (steps * ref_mv) / 64U;
}
static volatile nibp_hw_cut_reason_t cut_reason;  /* motivo del corte más reciente */

/* Dispara por software la misma tarea CLR que dispara el PPI. Con el canal GPIOTE en modo tarea el
 * registro OUT del GPIO no manda sobre el pin: sin esto, nibp_hw_rail_off()/nibp_hw_cut() no
 * bajarían el riel mientras el corte por hardware está armado. Sin efecto con el canal deshabilitado.
 * Solo escribe un registro: seguro desde ISR/k_timer. */
static inline void gpiote_force_rail_low(void)
{
	if (gpiote_clr_task_addr != 0U) {
		*(volatile uint32_t *)gpiote_clr_task_addr = 1U;
	}
}

static void cuff_timeout_cb(struct k_timer *t)
{
	ARG_UNUSED(t);
	/* Callback de k_timer = contexto de ISR del kernel: nada de logs/mutex/sleep. nibp_hw_cut()
	 * ya cumple esa condición (acceso directo a registros). */
	nibp_hw_cut();
	cut_reason = NIBP_HW_CUT_TIMEOUT;
	atomic_set(&cut_pending, 1);
}
K_TIMER_DEFINE(cuff_safety_timer, cuff_timeout_cb, NULL);

static void comp_isr(const void *arg)
{
	ARG_UNUSED(arg);

	if (NRF_COMP->EVENTS_UP != 0U) {
		NRF_COMP->EVENTS_UP = 0U;
		/* El corte del riel YA ocurrió sin CPU (PPI -> GPIOTE TASKS_CLR sobre P0.09, en
		 * paralelo a esta ISR). Acá solo se avisa al hilo NIBP; nunca se llama a
		 * nibp_hw_cut() desde esta ISR (no hace falta y evitamos tocar más registros de
		 * los necesarios en un contexto NVIC 2). */
		cut_reason = NIBP_HW_CUT_OVERPRESSURE;
		atomic_set(&cut_pending, 1);
	}
}

/* Configuración ESTÁTICA (una sola vez, al boot, dentro de nibp_hw_safe_init): PSEL/REF/TH del
 * COMP, canal GPIOTE en modo tarea sobre el riel y el canal PPI que los une. El COMP y el canal
 * PPI quedan DESHABILITADOS hasta nibp_hw_overpressure_arm(): no debe cortar nada fuera de un
 * ciclo (p.ej. con el riel ya apagado, el pin en 0 no tiene nada que cortar, pero el COMP seguiría
 * consumiendo corriente si quedara habilitado todo el tiempo). */
static void overpressure_hw_init(void)
{
	/* GPIOTE: NO se configura acá. Un canal en modo TAREA toma el control del pin: ignora el registro
	 * OUT del GPIO y OUTINIT lo FUERZA al configurarse. Configurarlo en el boot con valor inicial alto
	 * encendería el riel P0.09 en el arranque y dejaría sin efecto a gpio_pin_set (nibp_hw_rail_on/off).
	 * Por eso el canal se configura solo en nibp_hw_overpressure_arm() (riel ya encendido) y se libera
	 * en nibp_hw_overpressure_disarm(). */
	const uint32_t clr_task_addr = nrf_gpiote_task_address_get(NRF_GPIOTE,
									nrf_gpiote_clr_task_get(NIBP_COMP_GPIOTE_CH));
	gpiote_clr_task_addr = clr_task_addr;

	/* COMP: entrada analógica P0.02/AIN0 (misma entrada que la ruta DC del SAADC), modo
	 * single-ended. Sin corriente de histéresis (ISOURCE off): la histéresis la dan THUP/THDOWN.
	 * La referencia y los umbrales se fijan en CADA arm() (comp_set_trip), con el cero del ciclo; acá
	 * queda el disparo nominal de la recta por defecto, que ningún ciclo usa tal cual. */
	NRF_COMP->ENABLE = COMP_ENABLE_ENABLE_Disabled << COMP_ENABLE_ENABLE_Pos;   /* se habilita en arm() */
	NRF_COMP->PSEL = COMP_PSEL_PSEL_AnalogInput0 << COMP_PSEL_PSEL_Pos;          /* AIN0 = P0.02 */
	NRF_COMP->MODE = (COMP_MODE_MAIN_SE << COMP_MODE_MAIN_Pos) | (COMP_MODE_SP_Low << COMP_MODE_SP_Pos);
	comp_set_trip((uint32_t)(NIBP_DC_ZERO_MV + NIBP_HW_CUT_MMHG * NIBP_DC_MV_PER_MMHG + 0.5f));
	NRF_COMP->SHORTS = 0U;   /* sin atajos: el COMP sigue muestreando hasta nibp_hw_overpressure_disarm() */
	NRF_COMP->EVENTS_UP = 0U;
	NRF_COMP->EVENTS_DOWN = 0U;
	NRF_COMP->EVENTS_READY = 0U;
	NRF_COMP->EVENTS_CROSS = 0U;
	NRF_COMP->INTENSET = COMP_INTENSET_UP_Msk;

	IRQ_CONNECT(COMP_LPCOMP_IRQn, NIBP_COMP_IRQ_PRIO, comp_isr, NULL, 0);
	irq_enable(COMP_LPCOMP_IRQn);

	/* PPI: COMP.EVENTS_UP -> GPIOTE.TASKS_CLR[canal]. Reservado contra el controlador BLE igual
	 * que los canales de saadc_stream.c. Queda DESHABILITADO hasta el primer arm(). */
	if (nrfx_gppi_conn_alloc((uint32_t)&NRF_COMP->EVENTS_UP,
				  clr_task_addr, &comp_gpiote_ppi) != 0) {
		LOG_ERR("NIBP: sin canal PPI libre para el corte HW (COMP->GPIOTE P0.09)");
		return;
	}

	overpressure_inited = true;
	LOG_INF("NIBP hw: proteccion HW armable (COMP AIN0 -> PPI -> GPIOTE CLR P0.09) y k_timer "
		"de %d s listos", NIBP_CUFF_MAX_PRESSURIZED_MS / 1000);
}

uint32_t nibp_hw_overpressure_trip_mv(void)
{
	return comp_trip_mv;
}

int nibp_hw_overpressure_arm(uint32_t trip_mv)
{
	if (!overpressure_inited) {
		return -ENODEV;
	}

	/* Con el riel apagado no hay nada que cortar, y un canal en modo tarea con valor inicial alto lo
	 * ENCENDERÍA. Se arma solo con el riel ya encendido (nibp_hw_rail_on()). */
	if (!nibp_hw_rail_is_on()) {
		return -EPERM;
	}

	/* El canal está fijo (NIBP_COMP_GPIOTE_CH) y no se reserva con la API de nrfx: si otro módulo (el driver
	 * GPIO de Zephyr de lead-off/botón, por ejemplo) ya lo tomó, configurarlo le rompería su pin y el
	 * corte no sería nuestro. Antes de tocarlo se comprueba que esté libre (MODE = Disabled). Si está
	 * ocupado se rechaza: el ciclo sigue solo con el corte por software (ver nibp_control.c). */
	if (!gpiote_ch_ours &&
	    (NRF_GPIOTE->CONFIG[NIBP_COMP_GPIOTE_CH] & GPIOTE_CONFIG_MODE_Msk) != 0U) {
		LOG_ERR("NIBP: el canal GPIOTE %d ya está en uso por otro módulo: sin corte por hardware "
			"(cambiar NIBP_COMP_GPIOTE_CH en app_config.h)", NIBP_COMP_GPIOTE_CH);
		return -EBUSY;
	}

	atomic_set(&cut_pending, 0);
	cut_reason = NIBP_HW_CUT_NONE;

	/* GPIOTE en modo TAREA sobre P0.09 con valor inicial ALTO: coincide con el riel ya encendido, sin
	 * glitch. La tarea CLR[canal] baja el pin sin mirar la polaridad. */
	nrf_gpiote_task_configure(NRF_GPIOTE, NIBP_COMP_GPIOTE_CH, NRF_GPIO_PIN_MAP(0, 9),
				   NRF_GPIOTE_POLARITY_HITOLO, NRF_GPIOTE_INITIAL_VALUE_HIGH);
	nrf_gpiote_task_enable(NRF_GPIOTE, NIBP_COMP_GPIOTE_CH);
	gpiote_ch_ours = true;

	/* Disparo de ESTE ciclo (el COMP está deshabilitado desde el disarm anterior o desde el arranque). */
	comp_set_trip(trip_mv);

	NRF_COMP->EVENTS_UP = 0U;
	NRF_COMP->ENABLE = COMP_ENABLE_ENABLE_Enabled << COMP_ENABLE_ENABLE_Pos;
	NRF_COMP->TASKS_START = 1U;
	nrfx_gppi_conn_enable(comp_gpiote_ppi);

	k_timer_start(&cuff_safety_timer, K_MSEC(NIBP_CUFF_MAX_PRESSURIZED_MS), K_NO_WAIT);
	return 0;
}

void nibp_hw_overpressure_disarm(void)
{
	k_timer_stop(&cuff_safety_timer);
	if (overpressure_inited) {
		nrfx_gppi_conn_disable(comp_gpiote_ppi);
		NRF_COMP->TASKS_STOP = 1U;
		NRF_COMP->ENABLE = COMP_ENABLE_ENABLE_Disabled << COMP_ENABLE_ENABLE_Pos;

		/* Se libera el pin: vuelve a mandar el registro OUT. Primero se lo deja en BAJO (el riel NO
		 * debe reaparecer al soltar el canal, p.ej. tras un corte por PPI que dejó OUT en alto). */
		if (gpio_is_ready_dt(&rail_en)) {
			(void)gpio_pin_set_dt(&rail_en, 0);
		}
		gpiote_force_rail_low();
		if (gpiote_ch_ours) {
			nrf_gpiote_task_disable(NRF_GPIOTE, NIBP_COMP_GPIOTE_CH);
			gpiote_ch_ours = false;
		}
		atomic_set(&rail_state, 0);
	}
}

bool nibp_hw_cut_pending(nibp_hw_cut_reason_t *reason)
{
	if (atomic_cas(&cut_pending, 1, 0)) {
		if (reason != NULL) {
			*reason = cut_reason;
		}
		return true;
	}
	return false;
}

void nibp_hw_cut(void)
{
	/* Igual que nibp_hw_rail_off(): sin logs, sin mutex, sin sleep (llamable desde ISR/k_timer).
	 * El pin se baja SIEMPRE por si el flag y el pin divergieran. */
	gpiote_force_rail_low();   /* manda el pin si el canal GPIOTE está armado */
	if (gpio_is_ready_dt(&rail_en)) {
		(void)gpio_pin_set_dt(&rail_en, 0);
	}
	atomic_set(&rail_state, 0);

	/* Respaldo: fuerza también por GPIO la bomba a BAJO y la válvula a su nivel de ABIERTA (igual técnica que
	 * nibp_hw_safe_init()). Con el riel ya sin energía esto es belt-and-suspenders: sin el
	 * boost de 6 V ni el buck de 3 V (los dos detrás de Q4) no hay con qué mover el motor o el solenoide. */
	nrf_gpio_pin_clear(NRF_GPIO_PIN_MAP(NIBP_PUMP_PIN_PORT, NIBP_PUMP_PIN_NUM));
	nrf_gpio_pin_write(NRF_GPIO_PIN_MAP(NIBP_VALVE_PIN_PORT, NIBP_VALVE_PIN_NUM), VALVE_OPEN_LEVEL);
}

/* Aplica un duty (0..100 %) a un actuador (PWM_CH_*). Llamar con pwm_lock tomado. */
static int pwm_apply(uint32_t ch, uint8_t duty_pct)
{
	const struct device *dev = (ch == PWM_CH_PUMP) ? pump_pwm_dev : valve_pwm_dev;
	const uint32_t period = (ch == PWM_CH_PUMP) ? PUMP_PERIOD_NS : VALVE_PERIOD_NS;

	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	/* Válvula: con polaridad invertida el pin está en BAJO (sellada) durante el pulso, y con duty 0 el driver lo
	 * deja fijo en ALTO (abierta). */
	return pwm_set(dev, 0, period, (uint32_t)(((uint64_t)period * duty_pct) / 100U),
		       (ch == PWM_CH_VALVE) ? VALVE_PWM_FLAGS : PWM_POLARITY_NORMAL);
}

/* Duty de la bomba en el escalón `step` (0 .. NIBP_PUMP_RAMP_STEPS-1): interpolación lineal
 * START -> RUN redondeada. Con los valores por defecto: 30, 35, 39, 44 ... 95, 100 (16 escalones de 100 ms). */
static uint8_t ramp_duty_for_step(uint32_t step)
{
	const uint32_t span = NIBP_PUMP_RUN_DUTY_PCT - NIBP_PUMP_START_DUTY_PCT;
	const uint32_t last = NIBP_PUMP_RAMP_STEPS - 1U;

	return (uint8_t)(NIBP_PUMP_START_DUTY_PCT + (span * step + last / 2U) / last);
}

void nibp_hw_safe_init(void)
{
	/* 1) Riel de actuadores en BAJO (lo primero: es lo que da energía a bomba y válvula). */
	if (gpio_is_ready_dt(&rail_en)) {
		(void)gpio_pin_configure_dt(&rail_en, GPIO_OUTPUT_INACTIVE);
	} else {
		LOG_ERR("GPIO del riel de actuadores (P0.09) no disponible");
	}
	atomic_set(&rail_state, 0);
	pump_duty = 0;
	valve_seal = 0;
	ramp_active = false;

	/* 2) Bomba en BAJO y válvula en su nivel de ABIERTA por registro (sin depender del driver PWM). El idle
	 *    del PWM lo define el registro OUT del GPIO, así que esto también fija el nivel en reposo. */
	nrf_gpio_pin_clear(NRF_GPIO_PIN_MAP(NIBP_PUMP_PIN_PORT, NIBP_PUMP_PIN_NUM));
	nrf_gpio_cfg_output(NRF_GPIO_PIN_MAP(NIBP_PUMP_PIN_PORT, NIBP_PUMP_PIN_NUM));
	nrf_gpio_pin_write(NRF_GPIO_PIN_MAP(NIBP_VALVE_PIN_PORT, NIBP_VALVE_PIN_NUM), VALVE_OPEN_LEVEL);
	nrf_gpio_cfg_output(NRF_GPIO_PIN_MAP(NIBP_VALVE_PIN_PORT, NIBP_VALVE_PIN_NUM));

	/* 3) PWM de bomba y válvula con duty 0 (con duty 0 el driver no deja el periférico corriendo). */
	if (device_is_ready(pump_pwm_dev) && device_is_ready(valve_pwm_dev)) {
		(void)pwm_apply(PWM_CH_PUMP, 0);
		(void)pwm_apply(PWM_CH_VALVE, 0);
	} else {
		LOG_WRN("PWM0/PWM2 no disponibles en el arranque (pines de bomba/válvula quedan en bajo por GPIO)");
	}

	/* 4) Protección por hardware (COMP+PPI+GPIOTE) y temporizador de seguridad: configuración
	 *    ESTÁTICA una sola vez. Queda deshabilitada (sin consumir) hasta el primer arm(). */
	overpressure_hw_init();

	LOG_INF("NIBP hw: riel de actuadores y bomba en bajo, válvula abierta (S~ %s)", VALVE_OPEN_LEVEL ? "alto" : "bajo");
}

int nibp_hw_rail_on(void)
{
	if (!gpio_is_ready_dt(&rail_en)) {
		return -ENODEV;
	}
	if (nibp_hw_rail_is_on()) {
		return 0;   /* ya estaba encendido: el boost y el buck ya arrancaron */
	}
	/* nibp_hw_rail_off() puede haberse llamado desde ISR/k_timer (corte de seguridad) y no
	 * toca el PWM: pueden quedar duties > 0 de un ciclo anterior. Se llevan a 0 ANTES de dar
	 * energía para que bomba y válvula no arranquen de golpe al encender el riel. */
	nibp_hw_actuators_zero();
	atomic_set(&rail_state, 1);
	int rc = gpio_pin_set_dt(&rail_en, 1);

	if (rc != 0) {
		atomic_set(&rail_state, 0);
		return rc;
	}
	k_msleep(NIBP_RAIL_SETTLE_MS);   /* arranque del boost y del buck antes de sellar/inflar */
	LOG_INF("NIBP hw: riel de actuadores ON");
	return 0;
}

void nibp_hw_rail_off(void)
{
	/* Sin logs, sin mutex, sin sleep: llamable desde ISR/k_timer. Se baja el pin SIEMPRE (no se
	 * confía solo en el flag), por si el estado del pin y el flag divergieran. */
	gpiote_force_rail_low();   /* con el corte HW armado, OUT no manda sobre el pin */
	if (gpio_is_ready_dt(&rail_en)) {
		(void)gpio_pin_set_dt(&rail_en, 0);
	}
	atomic_set(&rail_state, 0);
}

bool nibp_hw_rail_is_on(void)
{
	return atomic_get(&rail_state) == 1;
}

bool nibp_hw_pwm_ready(void)
{
	return device_is_ready(pump_pwm_dev) && device_is_ready(valve_pwm_dev);
}

/* Aplica un duty a un canal validando argumento y riel. Llamar con pwm_lock tomado.
 * duty 0 nunca se rechaza: apagar siempre debe poder hacerse. */
static int actuator_set_locked(uint32_t ch, uint8_t duty_pct, uint8_t *state)
{
	if (duty_pct > 100U) {
		return -EINVAL;
	}
	if (duty_pct > 0U && !nibp_hw_rail_is_on()) {
		return -EPERM;   /* sin riel no hay energía: primero nibp_hw_rail_on() */
	}

	int rc = pwm_apply(ch, duty_pct);

	if (rc == 0) {
		*state = duty_pct;
	}
	return rc;
}

int nibp_hw_pump_set_duty(uint8_t duty_pct)
{
	k_mutex_lock(&pwm_lock, K_FOREVER);
	ramp_active = false;   /* un duty explícito siempre cancela la rampa */
	int rc = actuator_set_locked(PWM_CH_PUMP, duty_pct, &pump_duty);

	k_mutex_unlock(&pwm_lock);
	return rc;
}

int nibp_hw_pump_ramp_start(void)
{
	k_mutex_lock(&pwm_lock, K_FOREVER);
	ramp_active = false;
	int rc = actuator_set_locked(PWM_CH_PUMP, NIBP_PUMP_START_DUTY_PCT, &pump_duty);

	if (rc == 0) {
		ramp_t0_ms = k_uptime_get();
		ramp_active = true;
	}
	k_mutex_unlock(&pwm_lock);
	return rc;
}

bool nibp_hw_pump_ramp_tick(void)
{
	bool running;

	k_mutex_lock(&pwm_lock, K_FOREVER);
	if (!ramp_active) {
		k_mutex_unlock(&pwm_lock);
		return false;
	}

	const int64_t elapsed = k_uptime_get() - ramp_t0_ms;
	uint32_t step = (elapsed <= 0) ? 0U : (uint32_t)(elapsed / NIBP_PUMP_RAMP_STEP_MS);

	if (step >= (NIBP_PUMP_RAMP_STEPS - 1U)) {
		step = NIBP_PUMP_RAMP_STEPS - 1U;
		ramp_active = false;   /* llegó al duty de régimen */
	}

	const uint8_t target = ramp_duty_for_step(step);

	if (target != pump_duty) {
		if (actuator_set_locked(PWM_CH_PUMP, target, &pump_duty) != 0) {
			ramp_active = false;   /* riel caído o error del driver: no seguir escalando */
		}
	}
	running = ramp_active;
	k_mutex_unlock(&pwm_lock);
	return running;
}

uint8_t nibp_hw_pump_duty(void)
{
	return pump_duty;
}

int nibp_hw_valve_set_seal_pct(uint8_t seal_pct)
{
	/* NIBP_VALVE_ENERGIZED_SEALS == 1 (BUILD_ASSERT): % sellado == duty del PWM. */
	k_mutex_lock(&pwm_lock, K_FOREVER);
	int rc = actuator_set_locked(PWM_CH_VALVE, seal_pct, &valve_seal);

	k_mutex_unlock(&pwm_lock);
	return rc;
}

uint8_t nibp_hw_valve_seal_pct(void)
{
	return valve_seal;
}

int nibp_hw_valve_set_inverted(bool inverted)
{
	if (nibp_hw_rail_is_on()) {
		return -EBUSY;   /* la polaridad no se cambia con la válvula alimentada */
	}

	k_mutex_lock(&pwm_lock, K_FOREVER);
	const bool changed = (valve_inverted != inverted);

	valve_inverted = inverted;
	/* Nivel de reposo (registro OUT del GPIO) y PWM a duty 0 con los flags nuevos: el pin queda en ABIERTA. */
	nrf_gpio_pin_write(NRF_GPIO_PIN_MAP(NIBP_VALVE_PIN_PORT, NIBP_VALVE_PIN_NUM), VALVE_OPEN_LEVEL);
	(void)actuator_set_locked(PWM_CH_VALVE, 0, &valve_seal);
	k_mutex_unlock(&pwm_lock);

	if (changed) {
		LOG_INF("NIBP hw: polaridad de la válvula -> %s (S~ %s = abierta)", inverted ? "invertida" : "normal",
			inverted ? "alto" : "bajo");
	}
	return 0;
}

bool nibp_hw_valve_inverted(void)
{
	return valve_inverted;
}

void nibp_hw_actuators_zero(void)
{
	k_mutex_lock(&pwm_lock, K_FOREVER);
	ramp_active = false;
	(void)actuator_set_locked(PWM_CH_PUMP, 0, &pump_duty);
	(void)actuator_set_locked(PWM_CH_VALVE, 0, &valve_seal);
	k_mutex_unlock(&pwm_lock);
}

#else /* !CONFIG_HOLTER_ENABLE_NIBP : stub inactivo */

void nibp_hw_safe_init(void)
{
	/* Con la sección de presión inactiva P0.09, P0.10 y P1.11 los deja DESCONECTADOS
	 * unused_pins.c: acá no se toca nada. */
}

int nibp_hw_rail_on(void)
{
	return -ENOTSUP;
}

void nibp_hw_rail_off(void)
{
}

bool nibp_hw_rail_is_on(void)
{
	return false;
}

bool nibp_hw_pwm_ready(void)
{
	return false;
}

int nibp_hw_pump_set_duty(uint8_t duty_pct)
{
	return (duty_pct == 0U) ? 0 : -ENOTSUP;
}

int nibp_hw_pump_ramp_start(void)
{
	return -ENOTSUP;
}

bool nibp_hw_pump_ramp_tick(void)
{
	return false;
}

uint8_t nibp_hw_pump_duty(void)
{
	return 0;
}

int nibp_hw_valve_set_seal_pct(uint8_t seal_pct)
{
	return (seal_pct == 0U) ? 0 : -ENOTSUP;
}

uint8_t nibp_hw_valve_seal_pct(void)
{
	return 0;
}

void nibp_hw_actuators_zero(void)
{
}

int nibp_hw_overpressure_arm(uint32_t trip_mv)
{
	ARG_UNUSED(trip_mv);
	return -ENOTSUP;
}

uint32_t nibp_hw_overpressure_trip_mv(void)
{
	return 0U;
}

int nibp_hw_valve_set_inverted(bool inverted)
{
	ARG_UNUSED(inverted);
	return -ENOTSUP;
}

bool nibp_hw_valve_inverted(void)
{
	return false;
}

void nibp_hw_overpressure_disarm(void)
{
}

bool nibp_hw_cut_pending(nibp_hw_cut_reason_t *reason)
{
	ARG_UNUSED(reason);
	return false;
}

void nibp_hw_cut(void)
{
}

#endif /* CONFIG_HOLTER_ENABLE_NIBP */
