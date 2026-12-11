#ifndef BLE_GATT_H_
#define BLE_GATT_H_

#include <stdint.h>
#include "diag.h"

/* ============================================================
 *  Servidor GATT del Holter (rol periférico). El perfil, los
 *  UUIDs y el formato binario de cada característica DEBEN
 *  coincidir exactamente con el contrato del Nodo Cuidador
 *  (Nodo/src/holter_protocol.h y Nodo/src/ble_client.cpp):
 *
 *   Slow_Telemetry (notify, 1 Hz y una vez más en cada cambio de estado, 45 bytes LE):
 *     [0]     battery_pct      u8   (0xFF = sin dato: en Reposo no hay medición)
 *     [1-2]   heart_rate       u16  (0 = FC no válida)
 *     [3]     electrode_status u8
 *     [4]     pump_status      u8
 *     [5]     valve_status     u8
 *     [6]     fault_flags      u8   (FAULT_BIT_*)
 *     [7-10]  sbp              f32  (NaN = sin lectura válida)
 *     [11-14] dbp              f32  (NaN = sin lectura válida)
 *     [15-18] map              f32  (NaN = sin lectura válida)
 *     [19]    status_flags     u8   (SF_*)
 *     [20-23] sd_session_id    u32  (archivo en curso de la SD; 0 = no hay archivo legible)
 *     [24]    sd_file_seq      u8   (archivo dentro de la sesión: 0, +1 por reapertura tras error)
 *     [25-28] sd_frames        u32  (tramas de 512 B completas ya escritas: las que se pueden pedir)
 *     [29-30] sd_prio          u16  (tramas no-ECG en el índice prioritario; bit 15 = índice desbordado)
 *     [31]    sd_erase_state   u8   (SD_ERASE_*: borrado de la microSD pedido con Session_Control 02)
 *     [32-33] sd_erase_files   u16  (archivos .BIN borrados por el último borrado)
 *     [34]    reset_kind       u8   (RESET_KIND_* de reset_diag.h: causa del reinicio que precedió a este
 *                                    arranque: 1 alimentación, 2 pin, 3 watchdog, 4 error fatal, 5 lockup...)
 *     [35]    reset_detail     u8   (watchdog: checkpoints sin latido, bit0 ECG / bit1 NIBP / bit2 SD;
 *                                    error fatal: (razón << 3) | hilo, ver reset_diag.h)
 *     [36]    nibp_result      u8   (NIBP_RES_*: resultado del último INTENTO de medición de presión, también
 *                                    si no se pudo hacer: omitida u abortada)
 *     [37]    nibp_reason      u8   (omitida: SDF_SKIP_*; abortada: SDF_ABORT_*; inválida: nibp_est_status_t)
 *     [38-39] nibp_seq         u16  (+1 por intento terminado: el Nodo reconoce un resultado nuevo)
 *     [40-41] nibp_next_s      u16  (segundos hasta la próxima medición planificada; 0xFFFF = sin dato)
 *     [42]    start_result     u8   (START_RES_*: resultado del último pedido de inicio; la batería se mide
 *                                    al iniciar y un rechazo por batería crítica llega por aquí)
 *     [43]    start_batt_pct   u8   (batería medida en ese inicio, %; 0xFF = no se pudo leer y se inició igual)
 *     [44]    start_seq        u8   (+1 por inicio procesado: el Nodo reconoce un resultado nuevo)
 *   El Nodo acepta también 19 B (sin flags), 20 B (sin histórico), 34 B (sin causa de reinicio) y 36 B
 *   (sin resultado de presión) y 42 B (sin resultado del inicio) de firmwares anteriores.
 *   En Reposo sigue a 1 Hz con batería 0xFF, FC 0 y las banderas en 0 (salvo SF_INTERRUPTED).
 *
 *   Fast_Telemetry (notify, ~5 Hz, 102 bytes LE; requiere ATT_MTU >= 105: no se notifica
 *     hasta que el MTU está negociado, ver BLE_FAST_TEL_MIN_ATT_MTU en app_config.h). Prioridad baja y
 *     sin esperas: con 2 paquetes sin confirmar (enlace saturado o a distancia) el siguiente se descarta y
 *     el salto del contador le marca el hueco al Nodo:
 *     [0-99]    50 muestras de ECG, u16 LE consecutivas (rama de telemetría 0.5-40 Hz, con
 *               media escala de offset: ver ecg_analysis.c y ECG_DISP_* en app_config.h)
 *     [100-101] contador de paquete u16 LE (ecg_seq mod 65536). Sube de a 1 por paquete; si el MCU
 *               pierde continuidad del muestreo (buffer descartado) lo adelanta, así un salto
 *               marca un hueco en la traza. El Nodo acepta también paquetes de 100 B sin contador.
 *
 *   Parámetros de conexión: el Holter solicita intervalo 30-50 ms, latencia 0 y supervision
 *     timeout 4 s (BLE_CONN_* en app_config.h, CONFIG_BT_PERIPHERAL_PREF_* en prj.conf); el Nodo
 *     fija los mismos valores (Nodo/src/ble_client.cpp) para tolerar la coexistencia WiFi/BLE.
 *
 *   Alarms (notify, 1 byte): código de la alarma que acaba de levantarse (una notificación por
 *     evento: cada vez que la condición pasa de normal a alarma, con o sin ACK previo).
 *   Alarm_ACK (write, 1 byte): código de alarma confirmada. SIN timestamp: el MCU registra en la
 *     SD el ACK con su propio RTC (momento de recepción). El ACK no condiciona las alarmas futuras.
 *   Threshold_Setup (write, 5 bytes): [alarm_code u8][value f32 LE]
 *     Error ATT 0x0D si la longitud no es 5. Error ATT 0x13 (value not allowed) si el código no
 *     tiene umbral (0x01..0x05 y 0x11) ni es un parámetro del Modo Técnico (0x40..0x46: polaridad de la válvula,
 *     umbrales oscilométricos, recta mV/mmHg e intervalo de presión), el valor no es un entero, está fuera de
 *     rango (ver nvs_thresholds.h) o rompe el orden con su pareja.
 *   Session_Control (write):
 *     stop  = 1 byte:  00
 *     start = 8 bytes: 01 | año u16 | mes | día | hora | min | seg   (hora LOCAL del navegador; el
 *             Holter la programa en su RTC al iniciar)
 *     erase = 1 byte:  02   borra los registros (.BIN) de la microSD. Solo en Reposo: enciende VCC, monta,
 *             borra, desmonta y apaga (session.c). Responde OK al aceptarlo; el resultado va en
 *             Slow_Telemetry[31-33]. En monitoreo responde 0x13; con otro comando en curso, 0x82.
 *     Errores ATT: 0x0D longitud distinta de 1 y 8 (o start de 1 byte), 0x13 acción desconocida u
 *     hora inválida (calendario real, 2024..2099), 0x82 ocupado (otro inicio, parada o borrado en
 *     curso, o Apagado Seguro).
 *     El inicio responde OK de inmediato; la secuencia (VCC, batería, hora, OLED, SD) corre en session.c. La
 *     batería se mide al iniciar solo para informarla (Slow_Telemetry[43]): NADA cancela el inicio, ni la
 *     batería baja o ilegible ni un RTC que no se deja programar (se reintenta durante la sesión).
 *   La hora viaja dentro de Session_Control (no hay característica aparte).
 *
 *   Histórico de la SD (SINCRONIZACION_HISTORICO.md), prioridad mínima:
 *   SD_Sync_Request (write, UUID ...0009): [op u8][session u32][file_seq u8][start u32][count u16][tag u8]
 *     op 1 = pide tramas EN ORDEN desde la trama start; op 2 = pide tramas PRIORITARIAS (presión, eventos,
 *     encabezado, cierre) desde el rango start del índice prioritario (count se acota a
 *     SD_SYNC_MAX_FRAMES_PER_REQ y a lo disponible; reemplaza el pedido anterior); op 0 (1 B) = cancela. Errores ATT: 0x0D longitud, 0x13 otro archivo o
 *     start fuera de lo escrito, 0x82 sin archivo abierto.
 *   SD_Sync_Data (notify, UUID ...000a): fragmentos [tag u8][trama u32][offset u16][rango u32][datos] de la trama de 512 B
 *     tal como está en la tarjeta (con su CRC: el Nodo la valida al completarla).
 * ============================================================ */

void ble_gatt_init(void);

/* Bits de Slow_Telemetry[6] (fault_flags). */
#define FAULT_BIT_OVERPRESSURE   0x01  /* 0x13 */
#define FAULT_BIT_ACTUATOR       0x02  /* 0x14 */
#define FAULT_BIT_LOW_BATTERY    0x04  /* 0x11 */
#define FAULT_BIT_BAD_SIGNAL     0x08  /* 0x12 */
#define FAULT_BIT_COMMS_LOST     0x10  /* 0x15 */
#define FAULT_BIT_SD_FAIL        0x20  /* 0x17 */
#define FAULT_BIT_CUFF_PRESSURIZED 0x40 /* 0x16 */
#define FAULT_BIT_SYSTEM_FAULT   0x80  /* estado SYS_STATE_FAULT */

/* Bits de Slow_Telemetry[19] (iguales a SF_* de Nodo/src/holter_protocol.h). */
#define SF_SESSION       0x01  /* sesión de monitoreo activa */
#define SF_TIME_PROG     0x02  /* hora programada en el RTC al iniciar */
#define SF_SD_REC        0x04  /* SD grabando */
#define SF_SD_ERROR      0x08  /* error de SD */
#define SF_SETTLING      0x10  /* estabilizando el ECG tras el inicio */
#define SF_INTERRUPTED   0x20  /* la sesión anterior terminó por un reinicio del Holter */
#define SF_NIBP_MEASURING   0x40  /* medición de presión en curso (del inicio al fin del ciclo) */
#define SF_NIBP_LAST_VALID  0x80  /* el último ciclo de presión fue válido; se lee en el flanco de bajada de SF_NIBP_MEASURING */

/* Pide una notificación inmediata de Slow_Telemetry (cambio de estado) sin esperar al siguiente
 * segundo. Segura desde cualquier hilo; no hace nada si BLE no arrancó. */
void ble_gatt_request_slow_telemetry(void);

/* Resultado del último pedido de inicio (Slow_Telemetry[42]). */
#define START_RES_NONE           0   /* ningún inicio desde el arranque */
#define START_RES_OK             1   /* iniciado (batería medida o, si no se pudo leer, iniciado igual) */
#define START_RES_BATT_CRITICAL  2   /* SIN USO: el inicio ya no se rechaza por batería (queda el código reservado) */

/* Resultado del último intento de medición de presión (Slow_Telemetry[36]). */
#define NIBP_RES_NONE     0   /* todavía ninguno en esta sesión */
#define NIBP_RES_VALID    1
#define NIBP_RES_INVALID  2   /* el ciclo terminó pero la estimación no fue válida */
#define NIBP_RES_ABORTED  3   /* cortado: presión máxima, manga > 180 s o SAADC sin muestras */
#define NIBP_RES_SKIPPED  4   /* no se hizo: el estado no era adquisición ECG, o el SAADC no cambió de modo */
#define NIBP_RES_ACT_FAULT 5  /* el ciclo terminó, pero la presión no subió: falla del sistema de actuación (0x14).
                               * motivo = estado del estimador, como en NIBP_RES_INVALID */

/* Estado del borrado de la microSD (Slow_Telemetry[31]). */
#define SD_ERASE_IDLE     0   /* no se pidió desde el arranque */
#define SD_ERASE_RUNNING  1
#define SD_ERASE_OK       2
#define SD_ERASE_FAIL     3   /* la tarjeta no inicializó o no montó, o falló un borrado */

/* Errores ATT de aplicación de Session_Control. (0x81, batería crítica, ya no se usa.) */
#define ATT_ERR_BUSY           0x82

/* Bits de Slow_Telemetry[6] a partir de las alarmas activas y el estado (toma g_telemetry_mutex). */
uint8_t ble_gatt_fault_flags(void);

/* Notifica una alarma al central (la llama el trabajo de notificación de alarm_manager.c desde la
 * workqueue del sistema, donde Zephyr no espera buffer ATT). Devuelve 0 si se envió o si no hay
 * enlace / suscripción (se reenvía al suscribirse, MON-5); -ENOMEM o -EAGAIN si no hay buffer en
 * este momento (el llamador reintenta); otro negativo ante un error. */
int ble_gatt_notify_alarm(uint8_t code);

#ifdef CONFIG_HOLTER_DIAG
/* Solo diagnóstico (diag.c): instantánea del enlace. Devuelve 0 si hay conexión, -ENOTCONN si no
 * (out queda en cero salvo rssi = DIAG_RSSI_NA). */
int ble_gatt_diag_link(diag_ble_link_t *out);
#endif

#endif /* BLE_GATT_H_ */
