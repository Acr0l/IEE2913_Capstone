#include "ui_oled.h"
#include "telemetry.h"
#include "state_machine.h"
#include "i2c_bus.h"
#include "app_config.h"
#include "rtc_datetime.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/display/cfb.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <stdio.h>

LOG_MODULE_REGISTER(ui_oled, LOG_LEVEL_INF);

/* ------------------------------------------------------------------------
 *  Periférico: solo el OLED (ver el pinout autoritativo en holter_common.dtsi y la referencia rápida en
 *  app_config.h, Sección 1). Los botones, el buzzer y el LED rojo de la interfaz no se usan: sus pines los
 *  deja inactivos unused_pins.c y este módulo no los toca.
 * ------------------------------------------------------------------------ */
static const struct device *const display_dev = DEVICE_DT_GET(DT_ALIAS(oled0));

/* El OLED cuelga del dominio VCC: en Reposo no tiene alimentación y pierde toda su configuración.
 * Cada inicio de sesión hay que reinicializarlo por completo (oled_hw_up). Mientras `oled_powered` es
 * false NADA toca el bus ni el framebuffer. */
static volatile bool oled_powered;
static bool cfb_ready;                  /* cfb_framebuffer_init() reserva memoria: solo una vez */
static volatile bool splash_active;     /* texto de inicio en pantalla */
static rtc_datetime_t splash_dt;
static K_SEM_DEFINE(power_down_sem, 0, 1);

/* ------------------------------------------------------------------------
 *  Workqueue dedicada de baja prioridad (Sección "Tareas", ítem 6:
 *  "Tarea asíncrona dedicada a la pantalla OLED"). Aislada del hilo de
 *  Análisis (250 Hz) y del hilo de Control NIBP: un I2C lento hacia el
 *  OLED nunca compite por CPU con la adquisición en tiempo real.
 * ------------------------------------------------------------------------ */
#define UI_WORKQ_STACK_SIZE 2048
K_THREAD_STACK_DEFINE(ui_workq_stack, UI_WORKQ_STACK_SIZE);
static struct k_work_q ui_workq;
static const struct k_work_queue_config ui_workq_cfg = {
	.name = "ui_oled",
};

static struct k_work_delayable refresh_work;    /* refresco del dashboard, 1 Hz (MON-1) */
static struct k_work_delayable off_work;        /* apagado automático (solo con OLED_ALWAYS_ON = 0) */
static struct k_work splash_work;               /* enciende el OLED con el texto de inicio */
static struct k_work_delayable splash_end_work; /* texto de inicio -> pantalla normal */
static struct k_work power_down_work;           /* apaga el OLED antes de cortar VCC */

static bool display_visible;
static volatile bool fixed_screen_active; /* true en Falla/Apagado: pantalla fija, sin timeout */

/* Programa el apagado automático de la pantalla dentro de `ms`. Con OLED_ALWAYS_ON = 1 no hace nada: la
 * pantalla queda encendida hasta que termina el monitoreo (no hay botón con el que volver a encenderla). */
static void schedule_auto_off(int ms)
{
	if (OLED_ALWAYS_ON) {
		ARG_UNUSED(ms);
		return;
	}
	k_work_reschedule_for_queue(&ui_workq, &off_work, K_MSEC(ms));
}

/* ------------------------------------------------------------------------
 *  Acceso al bus I2C: el OLED tiene la MÁXIMA prioridad del bus (OLED > RTC >
 *  ADC, ver i2c_bus.h). Solo cfb_framebuffer_finalize() y display_blanking_*()
 *  generan tráfico I2C (cfb_print/clear solo tocan el framebuffer en RAM), por
 *  eso solo esas llamadas se envuelven. Con timeout: si el bus estuviera
 *  colgado se omite el cuadro en vez de bloquear la workqueue.
 * ------------------------------------------------------------------------ */
#define OLED_BUS_TIMEOUT_MS        200
#define OLED_BUS_TIMEOUT_FIXED_MS  500   /* pantallas de Falla/Apagado: más insistentes */

static int oled_flush(int timeout_ms)
{
	static uint32_t fails;
	int rc = i2c_bus_oled_lock(K_MSEC(timeout_ms));

	if (rc == 0) {
		rc = cfb_framebuffer_finalize(display_dev);
		i2c_bus_oled_unlock();
	}
	if (rc != 0 && (fails++ % 20U) == 0U) {
		LOG_WRN("OLED: cuadro omitido, bus I2C no disponible (rc=%d)", rc);
	}
	return rc;
}

static int oled_set_blank(bool blank, int timeout_ms)
{
	int rc = i2c_bus_oled_lock(K_MSEC(timeout_ms));

	if (rc == 0) {
		rc = blank ? display_blanking_on(display_dev) : display_blanking_off(display_dev);
		i2c_bus_oled_unlock();
	}
	return rc;
}

/* ------------------------------------------------------------------------
 *  Dibujo del dashboard (MON-1: FC, batería, íconos de bomba/válvula/
 *  electrodos, conexión BLE, y código de alarma si existe).
 * ------------------------------------------------------------------------ */
static void draw_dashboard(void)
{
	if (!oled_powered) {
		return;
	}

	telemetry_t snap;

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	snap = g_telemetry;
	k_mutex_unlock(&g_telemetry_mutex);

	char line[24];

	cfb_framebuffer_clear(display_dev, false);

	/* heart_rate_bpm == 0 = FC NO VÁLIDA (sin medición vigente): se muestra "--". */
	if (snap.heart_rate_bpm == 0U) {
		snprintf(line, sizeof(line), "FC:  -- bpm");
	} else {
		snprintf(line, sizeof(line), "FC: %3u bpm", snap.heart_rate_bpm);
	}
	cfb_print(display_dev, line, 0, 0);

	/* Batería: "--" mientras no hay medición. "SD!" avisa de un error de la microSD. */
	if (snap.battery_pct == BATTERY_NO_DATA) {
		snprintf(line, sizeof(line), "Bat:  --%%%s", snap.sd_error ? "  SD!" : "");
	} else {
		snprintf(line, sizeof(line), "Bat: %3u%%%s", snap.battery_pct,
			 snap.sd_error ? " SD!" : "");
	}
	cfb_print(display_dev, line, 0, 16);

	/* O = electrodos ok, X = lead-off | B/- bomba | V/- válvula | BLE S/N */
	snprintf(line, sizeof(line), "%c %c%c BLE:%c",
		 snap.electrode_status ? 'X' : 'O',
		 snap.pump_status ? 'B' : '-',
		 snap.valve_status ? 'V' : '-',
		 snap.ble_connected ? 'S' : 'N');
	cfb_print(display_dev, line, 0, 32);

#ifdef CONFIG_HOLTER_TEST
	/* Build de prueba (holter_test.conf): presión cada 5,5 min sin reintentos, NO es para pacientes. El aviso queda
	 * siempre a la vista: con una alarma, "PRB" reemplaza al contador (la fila tiene 12 caracteres). */
	if (snap.active_alarm_count > 0) {
		snprintf(line, sizeof(line), "ALM 0x%02X PRB", snap.active_alarms[0]);
	} else {
		snprintf(line, sizeof(line), "MODO PRUEBA");
	}
#else
	if (snap.active_alarm_count > 0) {
		snprintf(line, sizeof(line), "ALM 0x%02X (%u)",
			 snap.active_alarms[0], snap.active_alarm_count);
	} else {
		snprintf(line, sizeof(line), "Sin alarmas");
	}
#endif
	cfb_print(display_dev, line, 0, 48);

	(void)oled_flush(OLED_BUS_TIMEOUT_MS);
}

static void show_fixed_screen(const char *line1, const char *line2, const char *line3)
{
	if (!oled_powered) {
		return;
	}
	if (!display_visible) {
		if (oled_set_blank(false, OLED_BUS_TIMEOUT_FIXED_MS) == 0) {
			display_visible = true;
		}
	}

	cfb_framebuffer_clear(display_dev, false);
	if (line1) {
		cfb_print(display_dev, line1, 0, 0);
	}
	if (line2) {
		cfb_print(display_dev, line2, 0, 24);
	}
	if (line3) {
		cfb_print(display_dev, line3, 0, 48);
	}
	(void)oled_flush(OLED_BUS_TIMEOUT_FIXED_MS);
}

/* ------------------------------------------------------------------------
 *  Encendido/apagado del panel. Solo los píxeles encendidos consumen
 *  energía y la pantalla puede apagarse por completo mediante software.
 * ------------------------------------------------------------------------ */
/* true si quedó apagado (o ya lo estaba); false si el bus no lo permitió. */
static bool display_off(void)
{
	if (display_visible && oled_powered) {
		if (oled_set_blank(true, OLED_BUS_TIMEOUT_MS) != 0) {
			return false;
		}
		display_visible = false;
		LOG_INF("OLED: apagado (ahorro de energía)");
	}
	return true;
}

static void display_on_and_draw(void)
{
	if (!oled_powered) {
		return;
	}
	if (!display_visible) {
		if (oled_set_blank(false, OLED_BUS_TIMEOUT_MS) != 0) {
			return; /* bus no disponible: se reintenta en el próximo refresco o alarma */
		}
		display_visible = true;
	}
	draw_dashboard();
}

static void refresh_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (fixed_screen_active || splash_active || !oled_powered) {
		return;
	}
	if (display_visible) {
		draw_dashboard();
	} else if (OLED_ALWAYS_ON) {
		/* Pantalla siempre encendida y sin botón: si el bus no dejó encenderla, se reintenta en cada refresco. */
		display_on_and_draw();
	} else {
		return;   /* apagada por ahorro de energía: la vuelve a encender una alarma */
	}
	k_work_schedule_for_queue(&ui_workq, &refresh_work, K_MSEC(OLED_REFRESH_PERIOD_MS));
}

static void off_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (fixed_screen_active) {
		return; /* una pantalla fija (Falla/Apagado) no se auto-apaga */
	}
	if (display_off()) {
		k_work_cancel_delayable(&refresh_work);
	} else {
		/* Bus ocupado/colgado: reintenta apagar en 1 s (el OLED no debe quedar encendido). */
		k_work_reschedule_for_queue(&ui_workq, &off_work, K_SECONDS(1));
	}
}

/* Enciende el OLED (si estaba apagado), dibuja de inmediato y (re)arma el refresco periódico. La llama una
 * alarma nueva. Con OLED_ALWAYS_ON = 0 arma además el apagado a los OLED_DISPLAY_TIMEOUT_MS (si ya estaba
 * visible, extiende la ventana). */
static void wake_display(void)
{
	if (fixed_screen_active || !oled_powered) {
		return; /* Falla/Apagado tienen prioridad total; en Reposo no hay pantalla */
	}

	splash_active = false;   /* una alarma interrumpe el texto de inicio */
	(void)k_work_cancel_delayable(&splash_end_work);
	display_on_and_draw();
	k_work_schedule_for_queue(&ui_workq, &refresh_work, K_MSEC(OLED_REFRESH_PERIOD_MS));
	schedule_auto_off(OLED_DISPLAY_TIMEOUT_MS);
}

/* ------------------------------------------------------------------------
 *  Encendido y apagado del OLED con la sesión (dominio VCC)
 * ------------------------------------------------------------------------ */
/* Reinicializa el SSD1306 desde cero tras cortar y volver a dar VCC. La acción de PM RESUME del
 * driver solo reenvía "display on"; el chip, sin alimentación, perdió su configuración (carga de
 * bomba, multiplexado, orientación, contraste). Se vuelve a correr la init del driver, la misma que
 * Zephyr ejecuta al arrancar y que usa los valores del devicetree (si el chip no estaba
 * alimentado en el arranque de Zephyr, esa primera init falló sin consecuencias: aquí no se mira
 * device_is_ready). TODO-CONFIRM en banco: que el panel levante en cada inicio. */
static bool oled_hw_up(void)
{
	if (display_dev->ops.init == NULL) {
		LOG_ERR("OLED: el driver no expone init");
		return false;
	}

	int rc = i2c_bus_oled_lock(K_MSEC(OLED_BUS_TIMEOUT_FIXED_MS));

	if (rc == 0) {
		rc = display_dev->ops.init(display_dev);
		i2c_bus_oled_unlock();
	}
	if (rc != 0) {
		LOG_WRN("OLED: no se pudo inicializar (rc=%d); sin pantalla en esta sesión", rc);
		return false;
	}

	if (!cfb_ready) {
		if (cfb_framebuffer_init(display_dev) != 0) {
			LOG_ERR("OLED: cfb_framebuffer_init falló");
			return false;
		}
		cfb_framebuffer_set_font(display_dev, 0);
		cfb_ready = true;
	}

	/* Panel apagado mientras se limpia la memoria de pantalla (tras el encendido tiene basura). */
	(void)oled_set_blank(true, OLED_BUS_TIMEOUT_FIXED_MS);
	cfb_framebuffer_clear(display_dev, false);
	(void)oled_flush(OLED_BUS_TIMEOUT_FIXED_MS);
	oled_powered = true;
	display_visible = false;
	return true;
}

static void splash_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!oled_hw_up()) {
		return;
	}
	fixed_screen_active = false;
	splash_active = true;

	char l[24];

	cfb_framebuffer_clear(display_dev, false);
#ifdef CONFIG_HOLTER_TEST
	/* Build de prueba: se ve desde el primer instante, no recién en la pantalla normal (8 s después). */
	cfb_print(display_dev, "MODO PRUEBA", 0, 0);
	cfb_print(display_dev, "iniciado", 0, 16);
#else
	cfb_print(display_dev, "Monitoreo", 0, 0);
	cfb_print(display_dev, "iniciado", 0, 16);
#endif
	snprintf(l, sizeof(l), "%02u:%02u:%02u", splash_dt.hour, splash_dt.minute, splash_dt.second);
	cfb_print(display_dev, l, 0, 32);
	snprintf(l, sizeof(l), "%02u/%02u/%04u", splash_dt.day, splash_dt.month, splash_dt.year);
	cfb_print(display_dev, l, 0, 48);
	(void)oled_flush(OLED_BUS_TIMEOUT_FIXED_MS);
	if (oled_set_blank(false, OLED_BUS_TIMEOUT_FIXED_MS) == 0) {
		display_visible = true;
	}
	k_work_reschedule_for_queue(&ui_workq, &splash_end_work, K_MSEC(START_SPLASH_MS));
}

/* Fin del texto de inicio: pantalla normal. Con OLED_ALWAYS_ON = 1 queda encendida todo el monitoreo; con 0 se
 * apaga a los START_NORMAL_MS (una alarma la vuelve a encender). */
static void splash_end_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	splash_active = false;
	if (!oled_powered || fixed_screen_active) {
		return;
	}
	display_on_and_draw();
	k_work_schedule_for_queue(&ui_workq, &refresh_work, K_MSEC(OLED_REFRESH_PERIOD_MS));
	schedule_auto_off(START_NORMAL_MS);
}

static void power_down_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)k_work_cancel_delayable(&refresh_work);
	(void)k_work_cancel_delayable(&off_work);
	(void)k_work_cancel_delayable(&splash_end_work);
	splash_active = false;
	fixed_screen_active = false;
	if (oled_powered && display_visible) {
		(void)oled_set_blank(true, OLED_BUS_TIMEOUT_FIXED_MS);
	}
	display_visible = false;
	oled_powered = false;   /* a partir de aquí nada toca el bus */
	k_sem_give(&power_down_sem);
}

void ui_oled_session_start(const rtc_datetime_t *t)
{
	splash_dt = *t;
	k_work_submit_to_queue(&ui_workq, &splash_work);
}

void ui_oled_power_down(void)
{
	k_sem_reset(&power_down_sem);
	k_work_submit_to_queue(&ui_workq, &power_down_work);
	if (k_sem_take(&power_down_sem, K_MSEC(2000)) != 0) {
		LOG_WRN("OLED: no confirmó el apagado a tiempo");
	}
}

/* ------------------------------------------------------------------------
 *  API pública
 * ------------------------------------------------------------------------ */
/* Las tres funciones públicas se llaman desde hilos de tiempo real (Análisis
 * a 250 Hz, NIBP, batería). No dibujan en el contexto del LLAMADOR: un
 * refresco completo del SSD1306 por I2C tarda decenas de ms (bloquearía
 * el muestreo de ECG) y competiría con la workqueue de UI por el
 * framebuffer. Solo marcan estado y encolan trabajo en ui_workq, la tarea
 * asíncrona dedicada a la pantalla OLED. */
static struct k_work wake_work;
static struct k_work fault_work;
static struct k_work shutdown_work;

static void wake_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	wake_display(); /* no-op si ya hay una pantalla fija de Falla/Apagado */
}

static void fault_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_work_cancel_delayable(&off_work);
	k_work_cancel_delayable(&refresh_work);

	uint8_t code0 = 0;
	uint8_t count;

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	count = g_telemetry.active_alarm_count;
	if (count > 0) {
		code0 = g_telemetry.active_alarms[0];
	}
	k_mutex_unlock(&g_telemetry_mutex);

	/* Máx. 12 caracteres por línea (fuente 10x16 sobre 128 px): más largo
	 * se envuelve y se pisa con la línea siguiente. */
	char line2[24];

	snprintf(line2, sizeof(line2), "Cod: 0x%02X", code0);
	show_fixed_screen("** FALLA **", line2, "Ver Holter");

	LOG_ERR("UI: pantalla de Falla activada (0x%02X, %u alarma(s) activas)", code0, count);
}

static void shutdown_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	k_work_cancel_delayable(&off_work);
	k_work_cancel_delayable(&refresh_work);

	show_fixed_screen("Apagando...", "Bat. critica", NULL);

	LOG_WRN("UI: pantalla de Apagado Seguro activada");
}

void ui_oled_notify_alarm(uint8_t code)
{
	ARG_UNUSED(code);

	k_work_submit_to_queue(&ui_workq, &wake_work);
}

void ui_oled_show_fault(void)
{
	fixed_screen_active = true; /* de inmediato: bloquea cualquier wake/refresh pendiente */
	k_work_submit_to_queue(&ui_workq, &fault_work);
}

void ui_oled_show_shutdown(void)
{
	fixed_screen_active = true;
	k_work_submit_to_queue(&ui_workq, &shutdown_work);
}

void ui_oled_init(void)
{
	/* El OLED no se inicializa aquí: VCC está apagado. Lo hace oled_hw_up() al iniciar cada sesión. */
	oled_powered = false;
	display_visible = false;

	k_work_queue_init(&ui_workq);
	k_work_queue_start(&ui_workq, ui_workq_stack, UI_WORKQ_STACK_SIZE,
			    PRIO_UI_THREAD, &ui_workq_cfg);

	k_work_init(&wake_work, wake_work_handler);
	k_work_init(&fault_work, fault_work_handler);
	k_work_init(&shutdown_work, shutdown_work_handler);
	k_work_init(&splash_work, splash_work_handler);
	k_work_init(&power_down_work, power_down_handler);
	k_work_init_delayable(&splash_end_work, splash_end_handler);
	k_work_init_delayable(&refresh_work, refresh_work_handler);
	k_work_init_delayable(&off_work, off_work_handler);

	LOG_INF("UI local inicializada: OLED en el dominio VCC, se enciende con la sesión%s; sin botones ni buzzer",
		OLED_ALWAYS_ON ? " y queda encendido" : " y con cada alarma");
}
