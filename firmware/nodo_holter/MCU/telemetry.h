#ifndef TELEMETRY_H_
#define TELEMETRY_H_

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <stdint.h>
#include <stdbool.h>
#include "app_config.h" /* ECG_SAMPLES_PER_PACKET, MAX_ACTIVE_ALARMS, etc. */

/* ============================================================
 *  Estado global del sistema, análogo al struct Telemetry del
 *  Nodo Cuidador (Nodo/src/shared_state.h; el contrato BLE está en
 *  Nodo/src/holter_protocol.h), pero del lado del Holter. Única fuente de verdad consultada por:
 *    - ble_gatt.c        (arma los paquetes Slow/Fast/Alarms)
 *    - alarm_manager.c   (evalúa umbrales)
 *    - ui_oled.c         (dashboard local)
 *    - storage_sd.c      (registro crudo, si la SD está activa)
 *  Todo acceso debe hacerse bajo g_telemetry_mutex.
 * ============================================================ */

typedef enum {
	SYS_STATE_REPOSO = 0,
	SYS_STATE_ECG_ACQUISITION,
	SYS_STATE_NIBP_ACQUISITION,
	SYS_STATE_NIBP_DEFLATE,
	SYS_STATE_FAULT,
	SYS_STATE_SAFE_SHUTDOWN,
} system_state_t;

typedef struct {
	/* --- Estado general --- */
	system_state_t state;
	bool           ble_connected;
	bool           session_active;   /* derivado del estado: true en los estados de adquisición */

	/* --- Banderas de estado del monitoreo (Slow_Telemetry[19]; ver session.c) --- */
	bool time_programmed;       /* hora escrita y verificada en el DS3231 al iniciar */
	bool sd_recording;          /* la SD está grabando la sesión */
	bool sd_error;              /* la SD no monta, falló una escritura o falta la tarjeta */
	bool ecg_settling;          /* ventana de estabilización del ECG tras el inicio */
	bool session_interrupted;   /* la sesión anterior terminó por un reinicio (watchdog, fallo, corte) */
	uint8_t  sd_erase_state;    /* borrado de la microSD pedido por el Nodo: SD_ERASE_* (ble_gatt.h) */
	uint16_t sd_erase_files;    /* archivos .BIN borrados en el último borrado */

	/* --- ECG / frecuencia cardíaca --- */
	uint16_t heart_rate_bpm;
	uint8_t  electrode_status;   /* 0 = ok, bit0 = lead-off 1, bit1 = lead-off 2 */
	uint16_t ecg_fifo[ECG_SAMPLES_PER_PACKET];
	uint32_t ecg_seq;            /* nº de paquete Fast_Telemetry (ver ble_gatt.h); sube de a 1 por paquete y salta si se pierde continuidad */

	/* --- Presión arterial --- */
	float sbp_mmhg;             /* NAN mientras no haya una lectura válida (sesión nueva o Reposo) */
	float dbp_mmhg;             /* ídem */
	float map_mmhg;             /* ídem */
	bool  nibp_measuring;       /* hay un ciclo de presión en curso (Slow_Telemetry[19] bit 6) */
	bool  nibp_last_valid;      /* el último ciclo terminó con PAM/PAS/PAD válidos (bit 7); se actualiza al terminar el ciclo */
	float cuff_pressure_mmhg;   /* tendencia DC actual, para UI/depuración */
	uint8_t pump_status;        /* 0/1 */
	uint8_t valve_status;       /* 0/1 */
	/* Resultado del último intento de medición de presión (Slow_Telemetry[36-41], ver ble_gatt.h): para que el
	 * Nodo avise también cuando una medición NO se pudo hacer (omitida por batería, abortada por una falla). */
	uint8_t  nibp_result;       /* NIBP_RES_* (ble_gatt.h) */
	uint8_t  nibp_reason;       /* omitida: SDF_SKIP_*; abortada: SDF_ABORT_*; inválida: nibp_est_status_t */
	uint16_t nibp_seq;          /* +1 por cada intento terminado (el Nodo detecta resultados nuevos) */
	uint16_t nibp_next_s;       /* segundos hasta la próxima medición planificada; 0xFFFF = sin dato */

	/* Resultado del último pedido de INICIO (Slow_Telemetry[42-44]): la batería se mide al iniciar, después de
	 * responder el comando, así que un rechazo por batería crítica se informa por aquí. Sobrevive a la parada. */
	uint8_t start_result;       /* START_RES_* (ble_gatt.h); 0 = ningún inicio desde el arranque */
	uint8_t start_batt_pct;     /* batería medida al iniciar (%); BATTERY_NO_DATA (0xFF) si no se pudo leer */
	uint8_t start_seq;          /* +1 por cada inicio procesado (el Nodo detecta resultados nuevos) */

	/* --- Energía --- */
	uint8_t battery_pct;        /* BATTERY_NO_DATA (0xFF) mientras no hay medición (Reposo) */
	float   battery_voltage_v;

	/* --- Alarmas activas (lista en RAM, ver alarm_manager) --- */
	uint8_t active_alarms[MAX_ACTIVE_ALARMS];
	uint8_t active_alarm_count;
} telemetry_t;

extern telemetry_t g_telemetry;
extern struct k_mutex g_telemetry_mutex;

/* Banderas de un bloque hacia la SD (y, en la trama, nibble bajo del byte 1). El hueco previo lo agrega el
 * hilo de almacenamiento al detectar un salto de índice. */
#define SD_FLAG_SETTLING       0x1   /* ECG estabilizándose */
#define SD_FLAG_TIME_INVALID   0x2   /* hora del RTC no programada/verificada */
#define SD_FLAG_GAP            0x4   /* faltan datos antes de esta trama */
#define SD_FLAG_LEADOFF        0x8   /* electrodo suelto durante la trama */

/* Motivo de cierre (storage_close). */
#define SD_STOP_NORMAL         0     /* Session_Control stop */
#define SD_STOP_SAFE_SHUTDOWN  1     /* Apagado Seguro por batería crítica */

/* Señalizada por ecg_analysis.c cada vez que se completa un bloque de
 * ECG_SAMPLES_PER_PACKET muestras filtradas (g_telemetry.ecg_fifo listo
 * para ser leído). Consumida por el hilo de notificación Fast_Telemetry
 * en ble_gatt.c, evitando un timer/polling independiente. */
extern struct k_sem g_ecg_packet_ready_sem;

void telemetry_init(void);

/* Deja las mediciones y banderas del monitoreo en su valor de Reposo: FC 0, electrodos 0, presiones y
 * actuadores 0, batería BATTERY_NO_DATA, y bajas time_programmed, sd_recording, sd_error y
 * ecg_settling. No toca el estado, la conexión BLE, session_interrupted ni las alarmas. El llamador
 * NO debe tener el mutex tomado. */
void telemetry_reset_measurements(void);

/* Vacía la lista de alarmas activas, salvo el código `keep` (0 = ninguno). El llamador NO debe tener
 * el mutex tomado. */
void telemetry_clear_alarms_except(uint8_t keep);

/* Helpers de alarma (el llamador NO debe tener el mutex tomado) */
void telemetry_add_alarm(uint8_t code);
void telemetry_remove_alarm(uint8_t code);

#endif /* TELEMETRY_H_ */
