#ifndef ALARM_MANAGER_H_
#define ALARM_MANAGER_H_

#include <stdint.h>
#include <stdbool.h>

/* ============================================================
 *  Gestión centralizada de alarmas (ALM-1 a ALM-5).
 *
 *  - Mantiene la lista de alarmas activas en g_telemetry
 *    (vía telemetry_add_alarm / telemetry_remove_alarm).
 *  - Cada vez que una alarma pasa de INACTIVA a ACTIVA (evento nuevo)
 *    enciende el OLED, la registra en la microSD (si está activa) y
 *    la notifica por BLE (característica Alarms) desde la workqueue del
 *    sistema, sin bloquear al hilo que la detectó.
 *  - Además del búfer "activo" (deduplicado, para el dashboard),
 *    mantiene una lista independiente de alarmas PENDIENTES
 *    DE ACK, que sobrevive reconexiones BLE (MON-5): al reconectar,
 *    se retransmiten en ráfaga.
 *  - Registra cada evento (timestamp + código) y cada ACK (timestamp +
 *    código) en la microSD (ALM-5), si está activa.
 *
 *  El ACK del Nodo NO condiciona la generación de alarmas: solo quita la
 *  alarma de la lista de pendientes de reenvío y deja constancia en la SD.
 * ============================================================ */

void alarm_manager_init(void);

/* Levanta una alarma. Si estaba INACTIVA (la condición venía de la normalidad) es un evento
 * NUEVO: queda activa, se agrega a las pendientes de ACK, se registra en la microSD con el
 * timestamp del MCU, se enciende el OLED y se encola la notificación BLE. Si ya estaba activa no
 * hace nada más (la misma condición sostenida no repite la notificación). Es independiente del
 * ACK: si la condición terminó (clear) y reaparece, se notifica de nuevo aunque el evento
 * anterior nunca haya sido confirmado. Idempotente mientras la alarma siga activa. */
void alarm_manager_raise(uint8_t code);

/* Alarmas con VARIAS fuentes (plan §4.6/§7): hoy 0x12 (ECG y NIBP). Cada fuente levanta y retira SU bit;
 * la alarma solo se limpia cuando ninguna fuente sigue activa. */
#define ALM_SRC_ECG   0x01
#define ALM_SRC_NIBP  0x02
void alarm_manager_raise_src(uint8_t code, uint8_t src);
void alarm_manager_clear_src(uint8_t code, uint8_t src);

/* Da por terminada la condición (el llamador aplica la histéresis ALARM_HYST_*). La alarma
 * pasa a inactiva: la siguiente llamada a raise() será un evento nuevo. No es el ACK del
 * cuidador y no lo espera. */
void alarm_manager_clear(uint8_t code);

/* Ventana de estabilización del ECG tras iniciar el monitoreo (la abre y la cierra session.c).
 * Mientras dura, raise() de ALM_LEAD_OFF y ALM_MALA_CALIDAD no levanta nada: el transitorio del
 * AD8232 levantaría una alarma falsa en cada arranque. Se recuerda que la condición se dio y, al cerrar
 * la ventana, si sigue vigente (no hubo clear) se levanta entonces. */
void alarm_manager_begin_settling(void);
void alarm_manager_end_settling(void);

/* Deja el gestor sin alarmas: lista de activas, pendientes de ACK y cola de notificaciones BLE. Se
 * llama al iniciar y al detener el monitoreo. Conserva ALM_PERDIDA_COMMS, que la genera el enlace BLE
 * (ble_gatt.c) y no depende de la sesión. */
void alarm_manager_reset(void);

/* Llamado por ble_gatt.c al recibir una escritura en Alarm_ACK (1 byte: el código; SIN
 * timestamp). Quita la alarma de las pendientes de ACK y registra el ACK en la SD con el
 * timestamp del MCU al momento de recibirlo. No modifica si la alarma está activa o no. */
void alarm_manager_on_ack(uint8_t code);

/* Llamado por ble_gatt.c cuando el central se suscribe a Alarms (al reconectar): retransmite en
 * ráfaga las alarmas de la lista en RAM que aún no tienen ACK (MON-5). */
void alarm_manager_flush_pending_on_reconnect(void);

#endif /* ALARM_MANAGER_H_ */
