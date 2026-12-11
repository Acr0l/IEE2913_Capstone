#ifndef NIBP_CONTROL_H_
#define NIBP_CONTROL_H_

#include <stdint.h>
#include <zephyr/kernel.h>
#include "nibp_health.h"

/* ============================================================================
 *  Sección de presión ACTIVA por defecto (CONFIG_HOLTER_ENABLE_NIBP=y). Con la opción apagada
 *  (solo bring-up) nibp_control_init() solo registra un aviso y nibp_control_emergency_stop() no
 *  hace nada.
 *
 *  nibp_control.h — Hilo de Control NIBP.
 *
 *  K_THREAD dedicado exclusivamente a gobernar la máquina de estados
 *  neumática (PRS-1 a PRS-5):
 *    - Planifica por SLOTS ABSOLUTOS del RTC (paso 10, nibp_sched.h): de día (07:00-22:59) cada «intervalo
 *      de día» (15 min por defecto, ajustable desde el Modo Técnico) y de noche cada 60 min, más una medición
 *      de arranque a los 60 s de iniciar la sesión. Sin hora en el RTC usa el mismo intervalo como periodo fijo.
 *      Antes de cada ciclo solo exige el estado Adquisición ECG: ni la batería ni el RTC impiden medir. Una
 *      lectura inválida se reintenta una vez a los 2 min, solo de día. Los slots perdidos se saltan.
 *    - Controla PWM de bomba (inflado) y válvula (desinflado, meta 3 mmHg/s).
 *    - Lee ambas rutas del sensor de presión (DC y AC) desde la cola de 50 Hz
 *      que publica saadc_stream.c (TIMER3 -> PPI -> SAADC -> EasyDMA). Al
 *      empezar un ciclo activa los canales de presión del SAADC
 *      (saadc_stream_set_nibp) y al terminar los desactiva.
 *    - PRESIÓN MÁXIMA (NIBP_MAX_PRESSURE_MMHG): lo único que detiene una medición. Corte por software
 *      (2 muestras seguidas) y por hardware (COMP + PPI + GPIOTE sobre P0.09, sin CPU, ver nibp_hw.h), con
 *      alarma 0x13. Quedan el temporizador de NIBP_CUFF_MAX_PRESSURIZED_MS (0x16) y el corte si el SAADC deja
 *      de entregar muestras. Todo corte pasa por un único nibp_abort() interno (nibp_control.c).
 *    - Durante el desinflado, calcula MAP/SBP/DBP online (Angyal et al.).
 *    - SIN detectores de falla durante el ciclo (ni actuadores ni salud del sensor; el cero medido se acepta
 *      siempre). Al TERMINAR el ciclo, si la presión no había subido, informa «falla del sistema de actuación»:
 *      alarma 0x14, evento en la SD y NIBP_RES_ACT_FAULT. nibp_health.h solo aporta los tipos de las métricas y
 *      el catálogo de fallas del formato de la SD.
 *    - Tras un corte el monitoreo CONTINÚA: NIBP no pide SYS_STATE_FAULT, el hilo nunca se suspende y el
 *      planificador sigue con el slot siguiente. 0x13 y 0x16 se limpian con el siguiente ciclo válido; 0x14,
 *      con el siguiente ciclo en que la presión sube.
 * ============================================================================ */

void nibp_control_init(void);

/* Contadores de la sesión en curso para verificar PRS-6 (>= 70 % válidas, 20 diurnas y 7 nocturnas) y
 * para la trama de cierre de la SD. Se ponen en cero al iniciar cada sesión. Un slot cuenta en
 * *_total cuando se intenta (o se omite por una guarda); *_valid cuando termina con PAM/PAS/PAD válidos
 * (también si fue por el reintento). La medición de arranque no cuenta: no ocupa un slot. Lectura sin
 * bloqueo desde cualquier hilo (campos de 16 bits). */
typedef struct {
	uint16_t day_total, day_valid;
	uint16_t night_total, night_valid;
	uint16_t skipped_guard;   /* ciclos omitidos (el estado no era adquisición ECG, o el SAADC no cambió de modo) */
	uint16_t skipped_late;    /* slots perdidos por tiempo (ventana de arranque o atraso > NIBP_SLOT_LATE_MAX_S) */
	uint16_t aborted;         /* ciclos que partieron y terminaron por un corte (no cuenta las paradas de sesión) */
	uint16_t retries;         /* reintentos ejecutados tras una lectura inválida */
	uint16_t faults[NIBP_FAULT_COUNT];   /* índice = nibp_fault_t (formato de la trama de cierre). Solo se usa
	                                      * [NIBP_FAULT_PUMP_NO_ADVANCE]: ciclos terminados en que la presión no
	                                      * subió (falla del sistema de actuación) */
	uint16_t safety_aborts;   /* abortos de seguridad: sobrepresión (HW/SW) y manga presurizada > 180 s */
} nibp_cycle_stats_t;

void nibp_control_get_stats(nibp_cycle_stats_t *out);

/* Llamado por state_machine.c al entrar a Falla o Apagado Seguro y por session.c en la
 * parada: detiene inmediatamente bomba y válvula (duty 0) y APAGA EL RIEL de actuadores
 * (P0.09, ver nibp_hw.h), sin esperar al próximo ciclo del hilo NIBP. Al perder el riel la
 * válvula se abre sola. Solo contexto de hilo (toma g_telemetry_mutex); el corte desde ISR/
 * timer es nibp_hw_rail_off() / el corte por hardware de los pasos 5 y 6 del plan. */
void nibp_control_emergency_stop(void);

#endif /* NIBP_CONTROL_H_ */
