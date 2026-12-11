#include "state_machine.h"
#include "nibp_control.h"
#include "session.h"
#include "ui_oled.h"
#include "ecg_analysis.h"
#include "nvs_thresholds.h"
#include "rtc_time.h"
#include "storage_sd.h"
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(state_machine, LOG_LEVEL_INF);

/* Estados en los que el hilo de Análisis (muestreo ECG a 250 Hz) debe
 * estar activo. Centralizado acá (y no duplicado en ecg_analysis.c) para
 * que solo state_machine.c decida cuándo arrancar/detener el temporizador
 * — ver ecg_analysis_start/stop y watchdog.c (que consulta el mismo
 * criterio para decidir si exige su checkpoint). */
bool state_machine_is_acquiring(system_state_t s)
{
	return (s == SYS_STATE_ECG_ACQUISITION ||
		s == SYS_STATE_NIBP_ACQUISITION ||
		s == SYS_STATE_NIBP_DEFLATE ||
		s == SYS_STATE_FAULT);
}

void state_machine_init(void)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.state = SYS_STATE_REPOSO;
	g_telemetry.session_active = false;
	k_mutex_unlock(&g_telemetry_mutex);
}

system_state_t state_machine_get(void)
{
	system_state_t s;

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	s = g_telemetry.state;
	k_mutex_unlock(&g_telemetry_mutex);
	return s;
}

void state_machine_set(system_state_t new_state)
{
	system_state_t old_state;

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	old_state = g_telemetry.state;

	/* Transiciones prohibidas: ningún hilo puede "revivir" el sistema (p.ej. el
	 * Hilo NIBP al terminar su ciclo no puede forzar NIBP_DEFLATE ->
	 * ECG_ACQUISITION encima de un Apagado Seguro o de una parada de sesión).
	 * Apagado Seguro es terminal; desde Falla solo se sale a Apagado Seguro o
	 * a Reposo (Session_Control stop). */
	if ((old_state == SYS_STATE_SAFE_SHUTDOWN && new_state != SYS_STATE_SAFE_SHUTDOWN) ||
	    (old_state == SYS_STATE_FAULT && new_state != SYS_STATE_SAFE_SHUTDOWN &&
	     new_state != SYS_STATE_REPOSO && new_state != SYS_STATE_FAULT)) {
		k_mutex_unlock(&g_telemetry_mutex);
		LOG_WRN("Transición %d -> %d ignorada (estado terminal/falla)",
			old_state, new_state);
		return;
	}

	g_telemetry.state = new_state;
	/* "Sesión activa" = el sistema está en un estado de adquisición. Es la única fuente de este
	 * dato: se deriva siempre del estado. */
	g_telemetry.session_active = state_machine_is_acquiring(new_state);
	k_mutex_unlock(&g_telemetry_mutex);

	if (old_state == new_state) {
		return;
	}

	LOG_INF("Transición de estado: %d -> %d", old_state, new_state);

	/* Constancia en la SD (no crítica: se agrupa). Sin sesión grabando no hace nada. */
	const int16_t st_v[3] = { (int16_t)old_state, 0, 0 };

	(void)storage_put_event(SDF_EVT_STATE, (uint8_t)new_state, rtc_time_now_unix(), st_v, false);

	/* Gestión de energía/determinismo (ver ecg_analysis.h): arranca o
	 * detiene el temporizador de muestreo de 250 Hz solo al cruzar el
	 * borde del grupo de estados "adquisición activa", no en cada
	 * transición entre ellos (evita reiniciar el filtro/temporizador
	 * innecesariamente, p. ej. al pasar de Adquisición ECG a NIBP). */
	bool was_active = state_machine_is_acquiring(old_state);
	bool is_active = state_machine_is_acquiring(new_state);

	if (is_active && !was_active) {
		ecg_analysis_start();
	} else if (!is_active && was_active) {
		ecg_analysis_stop();
	}

	switch (new_state) {
	case SYS_STATE_FAULT:
		/* Estado de Falla: se suspende el Hilo de Control NIBP y el OLED muestra
		 * la pantalla de falla. */
		nibp_control_emergency_stop();
		ui_oled_show_fault();
		break;

	case SYS_STATE_SAFE_SHUTDOWN:
		/* Apagado seguro (PWR-6): detiene actuadores y muestra la pantalla de apagado. El cierre
		 * de la SD y el corte de VCC los hace el hilo de sesión (session.c).
		 * DECISIÓN DEL EQUIPO: NO se avisa el Apagado Seguro por BLE. El Nodo solo se
		 * entera por la alarma 0x11 (batería baja) o por pérdida de enlace. */
		nibp_control_emergency_stop();
		ui_oled_show_shutdown();
		break;

	default:
		break;
	}
}

void state_machine_on_critical_fault(void)
{
	state_machine_set(SYS_STATE_FAULT);
}

void state_machine_finish_boot(void)
{
	uint32_t cause = 0;

	if (hwinfo_get_reset_cause(&cause) != 0) {
		return;
	}
	(void)hwinfo_clear_reset_cause();

	/* El Holter SIEMPRE arranca en Reposo con VCC apagado: no reanuda ninguna sesión (una reanudación
	 * automática tras un fallo dejaría al paciente con el sistema encendido sin que nadie lo sepa).
	 * Solo se deja constancia y se informa al Nodo con SF_INTERRUPTED (ver session.c). */
	if (cause & (RESET_WATCHDOG | RESET_SOFTWARE | RESET_CPU_LOCKUP)) {
		LOG_WRN("Reinicio inesperado (causa 0x%x): el Holter queda en Reposo", (unsigned)cause);
	}
}

void state_machine_on_low_battery(void)
{
	session_request_safe_shutdown();
}
