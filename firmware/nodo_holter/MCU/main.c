/* ============================================================================
 *  main.c — Holter cardiovascular IEE2913, Grupo 2 (nRF52840 / Zephyr)
 *
 *  Orquesta únicamente la INICIALIZACIÓN de todos los módulos; toda la
 *  lógica de negocio vive en su propio .c (un hilo o workqueue dedicada
 *  por módulo, ver PRIO_* en app_config.h). El orden de inicialización
 *  importa y está documentado abajo, línea por línea.
 * ============================================================================ */

#include "app_config.h"
#include "nibp_hw.h"
#include "vcc.h"
#include "session.h"
#include "unused_pins.h"
#include "telemetry.h"
#include "state_machine.h"
#include "i2c_bus.h"
#include "rtc_time.h"
#include "nvs_thresholds.h"
#include "alarm_manager.h"
#include "storage_sd.h"
#include "lead_off.h"
#include "battery_monitor.h"
#include "ecg_analysis.h"
#include "nibp_control.h"
#include "ui_oled.h"
#include "ble_gatt.h"
#include "watchdog.h"
#include "diag.h"
#include "test_instr.h"
#include "reset_diag.h"

/* IMU DESHABILITADO A PROPÓSITO (sin hardware IMU integrado). Se deja el
 * #include y la llamada de init comentados, en vez de eliminarlos, para que
 * reactivarlo sea un cambio de una sola línea el día que el sensor esté
 * soldado (ver imu.h/imu.c y el nodo "holterimu" del overlay, con
 * status = "disabled"). */
/* #include "imu.h" */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

int main(void)
{
	LOG_INF("========================================================");
	LOG_INF(" Holter IEE2913 - Grupo 2 (Hoffmann / Landeta / Lorca)");
	LOG_INF(" Firmware Zephyr - nRF52840 (SuperMini)");
	LOG_INF("========================================================");

	/* -4) Causa del reinicio anterior (RESETREAS + marca en GPREGRET2): se lee ANTES que nada, porque
	 *     state_machine_finish_boot() borra RESETREAS. Distingue un corte de alimentación (cable,
	 *     conector, batería) de un watchdog o un error fatal del firmware; viaja al Nodo en
	 *     Slow_Telemetry[34-35]. Solo lee registros: no toca pines ni periféricos. */
	reset_diag_init();

	/* -3) Sección de presión en estado seguro: riel de actuadores (P0.09), bomba (P1.11) y
	 *     válvula (P0.10) en BAJO antes que cualquier otra cosa (plan, paso 3). Con
	 *     CONFIG_HOLTER_ENABLE_NIBP=n no hace nada (esos pines los desconecta unused_pins.c). */
	nibp_hw_safe_init();

	/* -2) VCC conmutado (P0.13) en BAJO antes que nada: el Holter nace en Reposo con el OLED, el
	 *     DS3231, el ADS1115 y la microSD sin alimentación (el AD8232 no depende de VCC). Solo session.c lo enciende (al iniciar el
	 *     monitoreo). */
	vcc_init();

	/* -1) Pines sin uso / de secciones inactivas (UNUSED_PINS_LIST, incluidos los botones SW1 y SW2 de la
	 *     interfaz y, si están desactivadas, las secciones de presión y de microSD): se dejan DESCONECTADOS
	 *     antes que nada (ni leen ni manejan nada). El buzzer (P1.04) y el LED rojo (P1.06), que ya no se
	 *     usan, quedan como salida fija en BAJO (INACTIVE_LOW_PINS_LIST). */
	unused_pins_init();

	/* 0) Árbitro del bus I2C (OLED > RTC > ADC de batería). Va PRIMERO: el RTC
	 *    y el monitor de batería se registran como tareas periódicas suyas, y
	 *    el OLED usa su lock. Su hilo de servicio arranca acá y el bus queda SUSPENDIDO
	 *    (VCC apagado) hasta que session.c lo reanude. */
	i2c_bus_init();

	/* 1) Reloj y estado global: no dependen de nada más y todo lo demás
	 *    los usa (timestamps, mutex/colas de g_telemetry). rtc_time_init()
	 *    solo registra la resincronización periódica del DS3231 (cada 10 s, con el bus activo):
	 *    sin VCC el chip no responde y la hora se programa al iniciar cada monitoreo. */
	rtc_time_init();
	telemetry_init();
	state_machine_init();

	/* 2) Umbrales persistentes (NVS) y gestor de alarmas: deben existir
	 *    antes de que cualquier hilo de adquisición pueda evaluar un
	 *    umbral o levantar una alarma. */
	nvs_thresholds_init();
	reset_diag_late_init();   /* detalle de un reinicio por watchdog guardado en flash (respaldo de GPREGRET2) */
	alarm_manager_init();

	/* 3) Interfaz de usuario local (solo el OLED: no hay botones, buzzer ni alarma manual): se
	 *    inicializa temprano porque alarm_manager_raise() y
	 *    state_machine_set() ya pueden invocarla desde el arranque
	 *    (p.ej. si el sistema bootea con batería baja). */
	ui_oled_init();

	/* 4) Periféricos de sensado/actuación e hilos de tiempo real.
	 *    IMU deliberadamente NO se inicializa (ver nota arriba). La sección de presión es un stub
	 *    solo con CONFIG_HOLTER_ENABLE_NIBP=n. lead_off_init() y storage_sd_init() dejan sus pines
	 *    desconectados (VCC apagado). */
	storage_sd_init();
	lead_off_init();
	battery_monitor_init();
	ecg_analysis_init();
	nibp_control_init();
	/* imu_init(); */

	/* 4b) Secuencia de inicio/parada del monitoreo. Después de nvs_thresholds_init(): lee de NVS si la
	 *     sesión anterior terminó sin cierre ordenado (SF_INTERRUPTED). Un reinicio, sea cual sea
	 *     su causa, deja al Holter en Reposo con VCC apagado: NUNCA se reanuda sola una sesión. */
	session_init();

	/* 5) Comunicación con el Nodo Cuidador (BLE GATT periférico). Se
	 *    inicializa después de que exista toda la telemetría que va a
	 *    notificar, para no depender de un orden de arranque implícito. */
	ble_gatt_init();

	/* 5a) Diagnóstico por puerto serial (solo con CONFIG_HOLTER_DIAG=y, ver diag.conf): con todos los
	 *     hilos ya creados y ANTES de state_machine_finish_boot(), que borra la causa de
	 *     reset que se informa en "#BOOT". */
	diag_init();
	test_instr_init();   /* build de prueba (CONFIG_HOLTER_TEST, holter_test.conf); macro vacía en producción */

	/* 5b) Fin del arranque: se deja constancia de la causa del reset y se borra. */
	state_machine_finish_boot();

	/* 6) Watchdog de hardware: SIEMPRE al final, una vez que todos los
	 *    hilos supervisados (Análisis y, si están activos, NIBP y
	 *    Almacenamiento) ya fueron creados. Con WATCHDOG_TIMEOUT_MS = 2000 ms (app_config.h),
	 *    watchdog_init() sella el timestamp inicial de cada checkpoint
	 *    justo antes de lanzar su propio hilo supervisor, que empieza a
	 *    alimentar el WDT desde su primera iteración (ver watchdog.c: no
	 *    hay una espera inicial bloqueante, porque excedería el timeout
	 *    de 2 s y reiniciaría el equipo en cada boot). El checkpoint de
	 *    Análisis solo se exige mientras el sistema está adquiriendo; el de
	 *    Almacenamiento, siempre que la SD esté activa (ver watchdog.c). */
	watchdog_init();

	LOG_INF("Inicialización completa. Sistema en SYS_STATE_REPOSO, "
		"esperando Session_Control por BLE.");

	/* main() no tiene más trabajo propio: todo el sistema vive en los
	 * hilos y workqueues ya lanzados. */
	return 0;
}
