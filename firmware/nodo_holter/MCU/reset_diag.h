#ifndef RESET_DIAG_H_
#define RESET_DIAG_H_

/* ============================================================================
 *  reset_diag.h — Causa del último reinicio, para distinguir en terreno un problema de
 *  HARDWARE (cable, conector, batería: el MCU se queda sin alimentación) de uno de FIRMWARE
 *  (watchdog por un hilo colgado, error fatal: assert, hard fault, desborde de pila).
 *
 *  Fuentes (ninguna necesita escribir flash en el momento de la falla):
 *   - RESETREAS del nRF52840 (vía hwinfo), leído al arrancar. El bootloader UF2 de Adafruit NO lo
 *     borra (lo dice su main.c): llega intacto a la aplicación. Un corte de alimentación o una
 *     caída de tensión (brown-out) deja RESETREAS en 0.
 *   - GPREGRET2 (registro retenido de 8 bits del POWER): sobrevive al reinicio por watchdog, por
 *     software y por pin, y se borra solo con un corte de alimentación. Antes de dejar expirar el
 *     WDT el supervisor anota qué checkpoint quedó sin latido; el manejador de errores fatales anota
 *     la razón y el hilo. Ni el bootloader UF2 (usa GPREGRET, no GPREGRET2) ni Zephyr lo tocan.
 *
 *  El resultado viaja en Slow_Telemetry[34-35] (ble_gatt.h) y queda en la SD con el evento
 *  «sesión anterior interrumpida».
 * ============================================================================ */

#include <stdint.h>

/* Slow_Telemetry[34]: tipo de reinicio de ESTE arranque. */
#define RESET_KIND_UNKNOWN   0
#define RESET_KIND_POWER     1   /* encendido o caída de tensión: alimentación (cable, conector, batería) */
#define RESET_KIND_PIN       2   /* pin/botón RESET */
#define RESET_KIND_WATCHDOG  3   /* WDT: detalle = máscara de checkpoints sin latido (RESET_WDT_*) */
#define RESET_KIND_FATAL     4   /* error fatal: detalle = (razón << 3) | hilo (RESET_THR_*) */
#define RESET_KIND_LOCKUP    5   /* CPU lockup (falla dentro de una falla) */
#define RESET_KIND_SOFTWARE  6   /* reinicio pedido por software, sin error fatal registrado */
#define RESET_KIND_OTHER     7   /* depuración, despertar de System OFF, etc. */

/* Detalle de RESET_KIND_WATCHDOG: bit por checkpoint (watchdog_checkpoint_t). 0 = WDT sin marca
 * (el propio supervisor no alcanzó a correr: CPU acaparada o interrupciones bloqueadas). */
#define RESET_WDT_ANALYSIS   0x01
#define RESET_WDT_NIBP       0x02
#define RESET_WDT_STORAGE    0x04

/* Hilo en que ocurrió el error fatal (bits 2..0 del detalle de RESET_KIND_FATAL). */
#define RESET_THR_OTHER      0   /* otro / desconocido */
#define RESET_THR_ECG        1   /* ecg_analysis */
#define RESET_THR_NIBP       2   /* nibp_control */
#define RESET_THR_STORAGE    3   /* storage_sd */
#define RESET_THR_BLE_APP    4   /* ble_fast_notify / ble_sd_sync */
#define RESET_THR_BT_STACK   5   /* pila BLE de Zephyr/NCS (BT RX, BT TX, MPSL) o workqueue del sistema */
#define RESET_THR_APP_OTHER  6   /* session, ui_oled, i2c_service, lead_off, flash_write, watchdog_super */
#define RESET_THR_MAIN_IDLE  7   /* main / idle */

/* Razón del error fatal (bits 5..3 del detalle): K_ERR_* de Zephyr acotado a 0..7.
 *   0 excepción de CPU (hard/bus/usage fault), 1 IRQ espuria, 2 DESBORDE DE PILA (guarda MPU),
 *   3 k_oops, 4 k_panic (incluye un __ASSERT fallido), 7 = otra razón (>= 7). */

/* Lee y clasifica la causa del reinicio y borra la marca de GPREGRET2. Llamar lo PRIMERO en main(). */
void reset_diag_init(void);

/* Tipo (RESET_KIND_*) y detalle del reinicio que precedió a este arranque. */
uint8_t reset_diag_kind(void);
uint8_t reset_diag_detail(void);

/* Texto corto del tipo de reinicio (para el log). */
const char *reset_diag_kind_str(uint8_t kind);

/* Completa el detalle de un reinicio por watchdog con la marca guardada en flash (respaldo de GPREGRET2).
 * Llamar después de nvs_thresholds_init(). */
void reset_diag_late_init(void);

/* La llama el supervisor del watchdog cuando deja de alimentar el WDT (máscara RESET_WDT_*): anota la marca
 * en GPREGRET2 y en flash. Si el checkpoint vuelve a latir antes del reinicio, reset_diag_clear_watchdog()
 * la borra (no debe explicar un reinicio futuro). */
void reset_diag_mark_watchdog(uint8_t stale_mask);
void reset_diag_clear_watchdog(void);

#endif /* RESET_DIAG_H_ */
