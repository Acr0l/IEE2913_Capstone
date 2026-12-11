#ifndef SESSION_H_
#define SESSION_H_

#include <stdint.h>
#include <stdbool.h>
#include "rtc_datetime.h"

/* ============================================================================
 *  session.h — Inicio y parada del monitoreo (única autoridad sobre VCC).
 *
 *  El Holter nace en Reposo con VCC apagado. Session_Control (BLE) pide el inicio o la parada;
 *  esas peticiones solo validan y encolan, y un hilo propio ejecuta la secuencia (el callback GATT
 *  no puede bloquear). Cualquier reinicio del MCU (watchdog, fallo, corte) vuelve a Reposo: NO se
 *  reanuda una sesión; solo se informa con el bit SF_INTERRUPTED de Slow_Telemetry.
 *
 *  INICIO (t = 0 al llegar el comando; tiempos en app_config.h). El monitoreo inicia SIEMPRE: ni la batería (baja
 *  o ilegible) ni el RTC (que no se deje programar) lo cancelan.
 *    VCC ON -> espera VCC_SETTLE_MS -> bus I2C activo, alarmas vaciadas, estabilización del ECG abierta
 *    -> batería medida (solo informativa; sin lectura battery_monitor.c reintenta cada BATTERY_ERROR_RETRY_MS, y
 *    si de verdad está agotada actúa el Apagado Seguro de siempre)
 *    -> lead-off habilitado y adquisición ECG -> hora escrita y verificada en el DS3231 (si falla, las tramas
 *    llevan «hora inválida» y rtc_time.c reintenta cada RTC_RESYNC_PERIOD_MS hasta lograrlo) -> OLED encendido
 *    con el texto de inicio -> la SD abre su archivo (en su hilo) -> Slow_Telemetry inmediata. Al
 *    cumplirse ECG_SETTLE_MS: fin de la estabilización (se habilitan 0x10 y 0x12).
 *
 *  BORRADO DE LA SD (comando erase, solo en Reposo):
 *    VCC ON -> espera VCC_SETTLE_MS -> la SD se monta, se borran los .BIN y se desmonta (hilo de la SD)
 *    -> VCC OFF. Ni ECG, ni I2C, ni OLED: el resto del dominio VCC queda encendido sin uso unos segundos.
 *
 *  PARADA (comando stop) y APAGADO SEGURO (batería crítica; terminal):
 *    ECG detenido -> SD cerrada y desmontada -> OLED apagado (en Apagado Seguro, tras mostrar la pantalla
 *    SHUTDOWN_SCREEN_MS) -> lead-off apagado y alarmas vaciadas -> I2C suspendido -> VCC OFF.
 * ============================================================================ */

typedef enum {
	SESSION_REQ_OK = 0,
	SESSION_REQ_BAD_TIME,        /* hora inválida (calendario real, 2024..2099) */
	SESSION_REQ_BUSY,            /* hay un inicio, una parada o un borrado en curso, o Apagado Seguro */
	SESSION_REQ_NOT_IDLE,        /* borrar la SD: solo en Reposo (no con un monitoreo en curso) */
} session_req_t;

/* Deja el VCC en Reposo y crea el hilo de sesión. Después de nvs_thresholds_init(). */
void session_init(void);

/* Llamadas desde el contexto BLE: no bloquean. Un inicio con la sesión ya activa, o una parada en
 * Reposo, no hacen nada y devuelven OK. */
session_req_t session_request_start(const rtc_datetime_t *local_time);
session_req_t session_request_stop(void);

/* Borrar los registros (.BIN) de la microSD. Solo en Reposo: el hilo de sesión enciende VCC, el hilo de la SD
 * monta, borra y desmonta, y se vuelve a apagar VCC. El progreso y el resultado van en g_telemetry.sd_erase_*
 * (Slow_Telemetry[31-33]). No bloquea. */
session_req_t session_request_erase_sd(void);

/* Batería crítica: pasa a Apagado Seguro y cierra todo. Se acepta siempre (también con un inicio o
 * una parada en curso). Segura desde cualquier hilo. */
void session_request_safe_shutdown(void);

#endif /* SESSION_H_ */
