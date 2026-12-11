#ifndef I2C_BUS_H_
#define I2C_BUS_H_

#include <zephyr/kernel.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* ============================================================================
 *  i2c_bus.h — Árbitro del bus I2C compartido (i2c0: P0.06 SDA / P0.08 SCL).
 *
 *  Clientes del bus:
 *    1) OLED SSD1306 (0x3C)  — MÁXIMA prioridad. Se accede por el driver
 *       Zephyr, por lo que ui_oled.c debe envolver cada operación que toque
 *       el bus (cfb_framebuffer_finalize, display_blanking_*) con
 *       i2c_bus_oled_lock()/i2c_bus_oled_unlock().
 *    2) RTC DS3231 (0x68)    — tarea periódica corta (RTC_RESYNC_PERIOD_MS).
 *    3) ADC ext. ADS1115 (0x48), uso exclusivo de batería — tarea periódica
 *       larga (BATTERY_SAMPLE_PERIOD_MS), la de menor prioridad.
 *
 *  Reglas de arbitraje:
 *    - Exclusión mutua: un solo mutex protege el bus. Cada transacción de
 *      RTC/ADC dura ~0.3-1 ms, así que el OLED espera como máximo una
 *      transacción (el k_mutex hereda prioridad).
 *    - OLED primero: mientras el OLED tiene el bus o lo está esperando
 *      (contador atómico), las transacciones de RTC/ADC ceden (esperan 1 ms
 *      y reintentan) en vez de competir por el mutex.
 *    - Entre RTC y ADC (tareas periódicas) decide un esquema RATE-MONOTONIC:
 *      si coinciden en el tiempo gana la de MENOR período (RTC antes que
 *      batería); la otra corre justo después. Una tarea atrasada más de
 *      I2C_BUS_TASK_MAX_LATE_MS se promueve (anti-inanición).
 *    - Las tareas corren en un ÚNICO hilo de servicio (PRIO_I2C_SERVICE_THREAD,
 *      por debajo de la UI), así que jamás dos tareas usan el bus a la vez.
 *
 *  Ningún hilo de tiempo real (Análisis ECG a 250 Hz, NIBP) toca el bus I2C:
 *  rtc_time_now_unix() se resuelve con una caché en RAM.
 * ============================================================================ */

/* Tarea periódica del bus. Corre en el hilo de servicio.
 * Retorno:  0  -> reprogramar tras `period_ms`.
 *          >0  -> reprogramar (reintento/diferido) en ese número de ms.
 *          <0  -> error ya registrado por la tarea; se reprograma tras `period_ms`.
 * No debe bloquear más de unas decenas de ms (usar el retorno >0 para esperar). */
typedef int (*i2c_task_fn_t)(void *ctx);

/* ---- Alimentación del dominio VCC ----
 * Con VCC apagado (Reposo) el OLED, el DS3231 y, según el cableado, los pull-up del bus no tienen
 * alimentación. i2c_bus_suspend() deja el bus sin uso (las operaciones fallan de inmediato con
 * -ESHUTDOWN, las tareas periódicas se pausan) y suspende i2c0 por PM de dispositivo (sus pines
 * pasan a desconectados). i2c_bus_resume() lo revierte y reprograma cada tarea periódica a un
 * período desde ahora. Solo las llama session.c; i2c_bus_init() deja el bus suspendido. */
int  i2c_bus_suspend(void);
int  i2c_bus_resume(void);
bool i2c_bus_is_powered(void);

/* Adelanta la próxima ejecución de la tarea periódica `name` a dentro de `delay_ms` (p. ej. la
 * lectura inmediata de batería al iniciar). No-op si no existe. */
void i2c_bus_kick_task(const char *name, uint32_t delay_ms);

/* Crea el hilo de servicio. Idempotente respecto al orden: las tareas pueden
 * registrarse antes o después. */
void i2c_bus_init(void);

/* Registra una tarea periódica. `period_ms` también define su prioridad
 * (menor período = mayor prioridad). Devuelve 0 o -ENOMEM si no hay cupo. */
int i2c_bus_register_task(const char *name, uint32_t period_ms, uint32_t first_delay_ms,
			  i2c_task_fn_t fn, void *ctx);

/* --- Acceso del OLED (prioridad máxima) --- */
int  i2c_bus_oled_lock(k_timeout_t timeout);   /* 0 ok, <0 timeout */
void i2c_bus_oled_unlock(void);

/* --- Acceso de baja prioridad (RTC, ADC): ceden ante el OLED --- */
int i2c_bus_write(uint16_t addr, const uint8_t *buf, size_t len);
int i2c_bus_burst_read(uint16_t addr, uint8_t reg, uint8_t *buf, size_t len);

#endif /* I2C_BUS_H_ */
