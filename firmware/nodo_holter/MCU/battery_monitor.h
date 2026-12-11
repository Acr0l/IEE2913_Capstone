#ifndef BATTERY_MONITOR_H_
#define BATTERY_MONITOR_H_

#include <stdint.h>
#include <zephyr/kernel.h>

/* ============================================================================
 *  battery_monitor.h — Medición de batería (PWR-2, PWR-6, PWR-7).
 *
 *  NO tiene hilo propio: es una tarea periódica del árbitro del bus I2C
 *  (i2c_bus.c). Solo corre con la sesión iniciada (con VCC apagado el bus no tiene alimentación y la
 *  batería queda en BATTERY_NO_DATA): session.c pide una lectura inmediata al iniciar y después se
 *  repite cada BATTERY_SAMPLE_PERIOD_MS (10 min), con la PRIORIDAD MÁS
 *  BAJA del bus (OLED > RTC > ADC). Cada vez la tarea:
 *    1. pone P1.00 en alto: alimenta al ADS1115 y habilita el divisor (BATT_MEAS_EN),
 *    2. espera el asentamiento (BATTERY_SETTLE_MS, sin bloquear el bus: la tarea vuelve al árbitro y la
 *       llaman de nuevo al cumplirse),
 *    3. lee el ADC EXTERNO por I2C (TI ADS1115, 0x48, uso exclusivo de batería),
 *    4. vuelve a bajar P1.00: ADS1115 y divisor sin alimentación, sin consumo (PWR-7).
 *
 *  - No mide mientras la bomba/válvula están activas (el pack se hunde varios
 *    cientos de mV): difiere la lectura hasta BATTERY_DEFER_MAX_TRIES veces.
 *  - Tensión del pack = GANANCIA * (V_ADC * BATTERY_DIVIDER_RATIO) + OFFSET (calibración de 2
 *    puntos, BATTERY_CAL_*; divisor 3.0). El porcentaje sale de una LUT de 10 puntos
 *    (6.0 V = 0 % ... 8.4 V = 100 %) con interpolación lineal.
 *  - ALM_BATERIA_BAJA (0x11) con HISTÉRESIS: se levanta con la carga en el umbral configurable
 *    (g_thresholds.batt_low_pct, 15 % por defecto) o menos y se limpia con carga >= umbral +
 *    BATTERY_ALARM_HYST_PCT (5 puntos).
 *  - Por debajo de 6.0 V de pack (el 0 %; BATTERY_SHUTDOWN_PACK_V) hace BATTERY_SHUTDOWN_CONFIRM_N
 *    re-lecturas de confirmación separadas BATTERY_CONFIRM_INTERVAL_MS (no se
 *    puede esperar al siguiente ciclo de 10 min) y recién entonces fuerza el
 *    Apagado Seguro (PWR-6).
 *  - Una lectura implausible (< BATTERY_PLAUSIBLE_MIN_V o error de bus) se
 *    trata como falla de medición: NUNCA dispara el Apagado Seguro.
 *
 *  Requiere i2c_bus_init() previo.
 * ============================================================================ */

void battery_monitor_init(void);

/* Última carga medida (%), si es más nueva que max_age_ms; BATTERY_NO_DATA si no hay lectura o es
 * demasiado vieja. Se olvida al cerrar cada sesión (battery_monitor_forget). */
uint8_t battery_monitor_last_pct(uint32_t max_age_ms);

/* Olvida la última lectura (y la cuenta de confirmación del Apagado Seguro). session.c la llama al cerrar cada
 * sesión: la batería de un monitoreo anterior no debe condicionar el siguiente (se mide de nuevo al iniciar). */
void battery_monitor_forget(void);

/* Última tensión de pack calibrada (V), con el mismo criterio de antigüedad; NAN si no hay dato. */
float battery_monitor_last_pack_v(uint32_t max_age_ms);

/* Tensión mínima del pack leída desde el último battery_monitor_reset_min() (V); NAN si no hubo lectura.
 * La publica la trama de cierre de la SD. session.c la pone a cero al iniciar cada sesión. */
float battery_monitor_min_pack_v(void);
void battery_monitor_reset_min(void);

/* Lectura BAJO DEMANDA: adelanta la medición al árbitro I2C y espera su resultado hasta `timeout`.
 * Mide aunque la bomba/válvula estén activas (el llamador decide el momento, p. ej. antes de
 * inflar con los actuadores apagados). Al volver, battery_monitor_last_pct()/_last_pack_v() ya
 * traen el dato nuevo y la alarma 0x11 / el Apagado Seguro se evaluaron como en una lectura normal.
 * Retorna 0 con lectura válida; -ESHUTDOWN sin VCC (sesión no iniciada); -ETIMEDOUT si no llegó
 * a tiempo; -EBUSY si otra solicitud está en curso; <0 (-ERANGE, error de bus) si la lectura
 * falló o fue implausible. NO llamar desde el hilo de servicio del bus I2C (interbloqueo). */
int battery_monitor_request_now(k_timeout_t timeout);

#endif /* BATTERY_MONITOR_H_ */
