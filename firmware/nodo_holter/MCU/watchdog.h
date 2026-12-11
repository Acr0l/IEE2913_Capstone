#ifndef WATCHDOG_H_
#define WATCHDOG_H_

#include <stdint.h>

/* ============================================================================
 *  watchdog.h — Supervisión por hardware (WDT) + checkpoints de hilos.
 *
 *  WDT del nRF52840 con límite de WATCHDOG_TIMEOUT_MS = 2000 ms (ver app_config.h).
 *  El hilo de Supervisión (baja prioridad a propósito) sólo alimenta el WDT
 *  si TODOS los checkpoints registrados abajo han "marcado latido" dentro
 *  de WATCHDOG_THREAD_STALE_MS; si el sistema está tan bloqueado que ni
 *  siquiera el hilo de Supervisión logra correr, el WDT expira por sí solo
 *  y fuerza el reset — comportamiento fail-safe deliberado, sin lógica de
 *  software adicional que pueda enmascarar el fallo real.
 *
 *  Se supervisan únicamente los hilos cuyo bloqueo indefinido representaría
 *  una pérdida real de función crítica (adquisición ECG, control NIBP,
 *  almacenamiento). El monitor de batería no es un hilo: corre como tarea
 *  periódica (10 min) del árbitro I2C y por eso NO puede ser un checkpoint.
 *  El checkpoint de NIBP solo se exige si la sección de presión está activa
 *  (CONFIG_HOLTER_ENABLE_NIBP) y el de almacenamiento solo si la SD está activa
 *  (CONFIG_HOLTER_ENABLE_SD). Un hilo SD colgado DURANTE una sesión no reinicia el Holter: se avisa
 *  con la alarma 0x17 y el monitoreo sigue (ver watchdog.c); fuera de sesión sí lo reinicia.
 *  Antes de dejar expirar el WDT el supervisor anota en GPREGRET2 qué checkpoint venció
 *  (reset_diag.h): el Nodo lo muestra como causa del reinicio.
 *  El hilo BLE y el de UI no participan del watchdog a propósito: una desconexión BLE o un OLED colgado no ponen en riesgo
 *  la seguridad del paciente ni la integridad de los datos.
 * ============================================================================ */

typedef enum {
	WATCHDOG_CHECKPOINT_ANALYSIS = 0,  /* ecg_analysis_thread, 250 Hz */
	WATCHDOG_CHECKPOINT_NIBP,          /* nibp_control_thread (solo con NIBP activo) */
	WATCHDOG_CHECKPOINT_STORAGE,       /* storage_sd_thread, itera cada <= 500 ms (se exige con la SD activa) */
	WATCHDOG_CHECKPOINT_COUNT,
} watchdog_checkpoint_t;

/* Instala y arma el WDT de hardware (WATCHDOG_TIMEOUT_MS) y arranca el
 * hilo de Supervisión. Debe llamarse al final de main(), una vez que todos
 * los demás hilos ya fueron creados (para no exigir checkpoints antes de
 * que existan). */
void watchdog_init(void);

/* Llamado por cada hilo supervisado, una vez por iteración de su bucle
 * principal, para indicar que sigue vivo y ejecutando su trabajo. Seguro
 * de llamar desde cualquier contexto de hilo (usa un spinlock interno). */
void watchdog_feed_checkpoint(watchdog_checkpoint_t cp);

/* Marca latido y da al checkpoint hasta max_ms para volver a marcar, para una operación lenta CONOCIDA
 * (inicializar y montar la microSD, leer su espacio libre, cerrarla). Si no vuelve a latir en ese
 * plazo se trata como colgado. max_ms = 0 termina un plazo pedido antes. */
void watchdog_checkpoint_grace(watchdog_checkpoint_t cp, uint32_t max_ms);

#ifdef CONFIG_HOLTER_DIAG
#include <stdint.h>

/* Solo diagnóstico (diag.c). Margen mínimo (ms) desde la última llamada: WATCHDOG_THREAD_STALE_MS
 * menos el mayor intervalo observado entre dos latidos del checkpoint. Puede ser negativo (el
 * supervisor habría dejado de alimentar el WDT). INT32_MAX = checkpoint no exigible / sin datos. */
int32_t watchdog_diag_take_min_margin_ms(watchdog_checkpoint_t cp);

/* Margen mínimo (ms) del WDT de hardware: WATCHDOG_TIMEOUT_MS menos el mayor intervalo entre dos
 * wdt_feed() desde la última llamada. INT32_MAX = WDT no armado / sin datos. */
int32_t watchdog_diag_take_hw_margin_ms(void);
#endif

#endif /* WATCHDOG_H_ */
