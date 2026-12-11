#include "telemetry.h"
#include <math.h>
#include <string.h>

telemetry_t g_telemetry;
K_MUTEX_DEFINE(g_telemetry_mutex);

K_SEM_DEFINE(g_ecg_packet_ready_sem, 0, 1);

void telemetry_init(void)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	memset(&g_telemetry, 0, sizeof(g_telemetry));
	g_telemetry.sbp_mmhg = NAN;   /* sin lectura válida: el Nodo muestra "--" */
	g_telemetry.dbp_mmhg = NAN;
	g_telemetry.map_mmhg = NAN;
	g_telemetry.state = SYS_STATE_REPOSO;
	g_telemetry.battery_pct = BATTERY_NO_DATA;   /* sin medición hasta iniciar el monitoreo */
	g_telemetry.nibp_next_s = 0xFFFFU;
	k_mutex_unlock(&g_telemetry_mutex);
}

void telemetry_reset_measurements(void)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.heart_rate_bpm = 0;
	g_telemetry.electrode_status = 0;
	g_telemetry.sbp_mmhg = NAN;
	g_telemetry.dbp_mmhg = NAN;
	g_telemetry.map_mmhg = NAN;
	g_telemetry.nibp_measuring = false;
	g_telemetry.nibp_last_valid = false;
	g_telemetry.cuff_pressure_mmhg = 0.0f;
	g_telemetry.pump_status = 0;
	g_telemetry.valve_status = 0;
	g_telemetry.nibp_result = 0;
	g_telemetry.nibp_reason = 0;
	g_telemetry.nibp_next_s = 0xFFFFU;
	g_telemetry.battery_pct = BATTERY_NO_DATA;
	g_telemetry.battery_voltage_v = 0.0f;
	g_telemetry.time_programmed = false;
	g_telemetry.sd_recording = false;
	g_telemetry.sd_error = false;
	g_telemetry.ecg_settling = false;
	k_mutex_unlock(&g_telemetry_mutex);
}

void telemetry_clear_alarms_except(uint8_t keep)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	uint8_t kept = 0;

	for (uint8_t i = 0; i < g_telemetry.active_alarm_count; i++) {
		if (keep != 0U && g_telemetry.active_alarms[i] == keep) {
			g_telemetry.active_alarms[kept++] = keep;
		}
	}
	g_telemetry.active_alarm_count = kept;
	k_mutex_unlock(&g_telemetry_mutex);
}

void telemetry_add_alarm(uint8_t code)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	for (uint8_t i = 0; i < g_telemetry.active_alarm_count; i++) {
		if (g_telemetry.active_alarms[i] == code) {
			k_mutex_unlock(&g_telemetry_mutex);
			return; /* ya activa, no duplicar (ALM-2/ALM-3) */
		}
	}
	if (g_telemetry.active_alarm_count < MAX_ACTIVE_ALARMS) {
		g_telemetry.active_alarms[g_telemetry.active_alarm_count++] = code;
	}
	k_mutex_unlock(&g_telemetry_mutex);
}

void telemetry_remove_alarm(uint8_t code)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	for (uint8_t i = 0; i < g_telemetry.active_alarm_count; i++) {
		if (g_telemetry.active_alarms[i] == code) {
			for (uint8_t j = i; j < g_telemetry.active_alarm_count - 1; j++) {
				g_telemetry.active_alarms[j] = g_telemetry.active_alarms[j + 1];
			}
			g_telemetry.active_alarm_count--;
			break;
		}
	}
	k_mutex_unlock(&g_telemetry_mutex);
}
