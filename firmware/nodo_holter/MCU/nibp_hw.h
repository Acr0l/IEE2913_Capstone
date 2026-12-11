#ifndef NIBP_HW_H_
#define NIBP_HW_H_

#include <stdbool.h>
#include <stdint.h>

/* ============================================================================
 *  nibp_hw.h — Capa de hardware de la sección de presión (Plan de cambios, paso 3).
 *
 *  Gobierna el riel de actuadores, el estado seguro de arranque, el PWM de bomba y válvula y la
 *  protección por hardware:
 *
 *    Riel de actuadores = P0.09 (alias nibp_rail_en, activo en alto). Conecta +BATT (Q4) al boost de
 *    6 V de la bomba y, en paralelo, al buck de 3 V de la válvula y, en la PCB, alimenta también el
 *    sensor de presión y su amplificador AC (con el riel apagado la ruta DC no entrega el cero real).
 *
 *    Política del riel:
 *      - ON  : al empezar el auto-cero de cada ciclo, con bomba y válvula a duty 0 (el sensor necesita
 *              energía para medir el cero) (nibp_hw_rail_on()).
 *      - OFF : después de verificar el vaciado o ante CUALQUIER abort/parada.
 *              Con el riel apagado la válvula pierde energía y se abre sola (fail-safe); con el
 *              riel encendido y duty 0 también está abierta.
 *
 *  PWM de bomba (P1.11, PWM0) y válvula (P0.10, PWM2), portadoras NIBP_PUMP_PWM_HZ (100 Hz) y
 *  NIBP_VALVE_PWM_HZ (10 Hz) — paso 4 del plan:
 *      - Bomba: duty fijo o ARRANQUE SUAVE (rampa NIBP_PUMP_START_DUTY_PCT -> NIBP_PUMP_RUN_DUTY_PCT
 *        en NIBP_PUMP_RAMP_STEPS escalones de NIBP_PUMP_RAMP_STEP_MS) para bajar el pico de
 *        corriente del motor (VT-20: < 1,5 A).
 *      - Válvula NA (normalmente ABIERTA: sin energía deja salir el aire): ENERGIZADA = SELLADA (NIBP_VALVE_ENERGIZED_SEALS = 1). Su duty se expresa
 *        como % SELLADO; 0 % = sin energía = abierta = estado fail-safe.
 *      - Ningún duty > 0 se aplica con el riel apagado (-EPERM): primero nibp_hw_rail_on().
 *      - Solo contexto de HILO (el driver PWM no es seguro desde ISR). Las funciones de PWM se
 *        serializan con un mutex interno; la rampa NO usa timers ni hilos: la avanza el hilo
 *        NIBP llamando a nibp_hw_pump_ramp_tick() en cada vuelta de su lazo, así que un abort
 *        (duty 0) no puede competir con un escalón pendiente.
 *
 *  Protección por hardware (paso 5) y temporizador de seguridad + corte de respaldo (paso 6):
 *
 *    Capa 2 (HW, sin CPU): el comparador analógico (COMP) del nRF52840 mira P0.02/AIN0 (misma
 *    entrada que la ruta DC del SAADC). Su EVENTS_UP se encadena por PPI a una tarea CLR de
 *    GPIOTE sobre P0.09: el corte del riel NO pasa por la CPU. La ISR del COMP solo levanta un
 *    flag atómico (nibp_hw_cut_pending()); el hilo NIBP lo completa (alarma + registro) en su
 *    propio lazo, en <= 20 ms. Se arma/desarma una vez por ciclo (nibp_hw_overpressure_arm() /
 *    _disarm()), no queda armado entre ciclos. El umbral es una TENSIÓN en el pin y se fija al armar,
 *    con el cero recién medido y la calibración vigente (ver NIBP_MAX_PRESSURE_MMHG en app_config.h).
 *
 *  Polaridad del pin de la válvula (S~): configurable en ejecución (nibp_hw_valve_set_inverted(), Modo
 *  Técnico del Nodo). Solo cambia qué nivel del pin significa «energizada»; el % SELLADO no cambia.
 *
 *    Temporizador de seguridad: un k_timer de NIBP_CUFF_MAX_PRESSURIZED_MS (180 s) se arma junto
 *    con el COMP. Su callback (contexto de ISR del kernel) SOLO ejecuta nibp_hw_cut() y deja el
 *    mismo flag atómico con el motivo NIBP_HW_CUT_TIMEOUT; cubre un hilo NIBP colgado.
 *
 *    nibp_hw_cut(): corte de bajo nivel, SOLO acceso directo a registros (sin drivers, sin
 *    mutex). Baja el riel (como nibp_hw_rail_off()) y además fuerza a bajo por GPIO los pines de
 *    bomba y válvula, igual que nibp_hw_safe_init(). Seguro desde CUALQUIER contexto: lo usan la
 *    tarea GPIOTE (sin CPU), el callback del k_timer y, si se agrega más adelante, un respaldo en
 *    la ISR del SAADC.
 *
 *  Con CONFIG_HOLTER_ENABLE_NIBP=n todo este módulo es un stub: no toca ningún pin (P0.09,
 *  P0.10 y P1.11 los deja DESCONECTADOS unused_pins.c) y nibp_hw_rail_on() devuelve -ENOTSUP.
 * ============================================================================ */

/* Estado seguro de arranque. Llamar al INICIO de main(), antes que cualquier otro módulo:
 *   - P0.09 (riel) como salida en BAJO,
 *   - P1.11 (bomba) y P0.10 (válvula) como salida en BAJO, PWM0 y PWM2 con duty 0.
 * Un reset (incluido el del watchdog) no garantiza el estado de los pines, y los pull-down
 * externos de compuerta (S7) solo cubren el instante previo a esta llamada. */
void nibp_hw_safe_init(void);

/* Enciende el riel y espera NIBP_RAIL_SETTLE_MS (arranque del boost y del buck). Antes de dar energía
 * lleva bomba y válvula a duty 0 (un corte desde ISR no toca el PWM). SOLO contexto de hilo
 * (duerme). Devuelve 0, o un errno si el pin no está disponible / la sección está inactiva.
 * Idempotente: si el riel ya estaba encendido no vuelve a esperar. */
int nibp_hw_rail_on(void);

/* Apaga el riel. Seguro desde CUALQUIER contexto (hilo, ISR, k_timer): no duerme, no toma
 * mutex, no loguea. Idempotente. */
void nibp_hw_rail_off(void);

/* true si el firmware tiene el riel encendido. */
bool nibp_hw_rail_is_on(void);

/* true si PWM0 (bomba) y PWM2 (válvula) están listos para usarse. */
bool nibp_hw_pwm_ready(void);

/* Duty fijo de la bomba, 0..100 %. CANCELA cualquier rampa en curso. 0 siempre se aplica
 * (apagar nunca se rechaza). Devuelve 0, -EPERM (duty > 0 con el riel apagado), -EINVAL
 * (> 100), -ENODEV o el error del driver PWM. */
int nibp_hw_pump_set_duty(uint8_t duty_pct);

/* Arranque suave de la bomba: aplica de inmediato NIBP_PUMP_START_DUTY_PCT y deja armada la
 * rampa hacia NIBP_PUMP_RUN_DUTY_PCT. Quien la arma DEBE llamar a nibp_hw_pump_ramp_tick() en
 * cada vuelta de su lazo (cada <= NIBP_PUMP_RAMP_STEP_MS). Mismos errores que
 * nibp_hw_pump_set_duty(). */
int nibp_hw_pump_ramp_start(void);

/* Avanza la rampa según el tiempo transcurrido (no bloquea). Devuelve true mientras la rampa
 * siga en curso y false si ya llegó al duty de régimen, no había rampa o se canceló. */
bool nibp_hw_pump_ramp_tick(void);

/* Duty actual de la bomba, 0..100 % (para telemetría y para registrar VT-20). */
uint8_t nibp_hw_pump_duty(void);

/* Válvula NA (normalmente abierta): fracción del tiempo SELLADA (energizada), 0..100 %. 0 = sin energía = abierta.
 * Mismos errores que nibp_hw_pump_set_duty(). */
int nibp_hw_valve_set_seal_pct(uint8_t seal_pct);

/* Porcentaje SELLADO actual de la válvula, 0..100 %. */
uint8_t nibp_hw_valve_seal_pct(void);

/* Bomba y válvula a duty 0 (válvula abierta). No toca el riel. */
void nibp_hw_actuators_zero(void);

/* ---- Protección por hardware (COMP+PPI+GPIOTE) y temporizador de 180 s (plan, pasos 5 y 6) ---- */

/* Motivo del corte de bajo nivel detectado por nibp_hw_cut_pending(). */
typedef enum {
	NIBP_HW_CUT_NONE = 0,
	NIBP_HW_CUT_OVERPRESSURE,  /* comparador (COMP): EVENTS_UP, por sobre NIBP_HW_CUT_MMHG */
	NIBP_HW_CUT_TIMEOUT,       /* k_timer de NIBP_CUFF_MAX_PRESSURIZED_MS (180 s) expiró */
} nibp_hw_cut_reason_t;

/* Arma la protección del ciclo: fija el disparo del comparador en la primera tensión que puede dar EN o SOBRE
 * `trip_mv` (mV en el pin P0.02: cero medido + presión máxima x mV/mmHg), habilita el comparador y el canal
 * PPI->GPIOTE (corte sin CPU) y arranca el k_timer de seguridad. Limpia cualquier corte pendiente de un ciclo
 * anterior. Llamar en contexto de HILO, justo después de nibp_hw_rail_on() y ANTES de sellar la válvula (§3.2).
 * Devuelve 0, o un errno si el comparador/GPIOTE no están disponibles. Con trip_mv sobre 2400 mV (la referencia
 * interna más alta) el disparo queda en 2400 mV. */
int nibp_hw_overpressure_arm(uint32_t trip_mv);

/* Tensión real de disparo del comparador fijada por el último arm(), mV (0 si nunca se armó). */
uint32_t nibp_hw_overpressure_trip_mv(void);

/* Polaridad del pin de la válvula: false = S~ en ALTO energiza (sella); true = S~ en BAJO energiza (la placa
 * invierte). Deja el pin en el nivel de ABIERTA de la polaridad nueva y el PWM en duty 0. Solo con el riel
 * APAGADO (devuelve -EBUSY si está encendido: no se cambia a mitad de un ciclo). Contexto de HILO. */
int nibp_hw_valve_set_inverted(bool inverted);
bool nibp_hw_valve_inverted(void);

/* Desarma: detiene el k_timer y deshabilita el comparador y el canal PPI->GPIOTE. Contexto de
 * HILO. Llamar al terminar el ciclo (normal o abort), junto con nibp_hw_rail_off() (la llama
 * nibp_hw_actuators_zero()/el envoltorio de "apagar todo" de nibp_control.c). Idempotente. */
void nibp_hw_overpressure_disarm(void);

/* true si el corte por hardware (COMP) o el temporizador de 180 s cortaron el riel desde el
 * último nibp_hw_overpressure_arm(). Si es true, deja el motivo en *reason (si no es NULL) y
 * limpia el flag (se consume una sola vez). El hilo NIBP debe sondear esto en CADA vuelta de los
 * lazos de inflado/desinflado (periodo <= 20 ms) y, si da true, completar el aborto (alarma 0x13
 * u 0x16, registro) con nibp_abort(); el corte del riel YA ocurrió sin CPU, esto solo notifica. */
bool nibp_hw_cut_pending(nibp_hw_cut_reason_t *reason);

/* Corte de bajo nivel: SOLO acceso directo a registros (sin drivers, sin mutex, no duerme, no
 * loguea). Baja el riel de actuadores y fuerza a BAJO por GPIO los pines de bomba y válvula.
 * Seguro desde CUALQUIER contexto (hilo, ISR, k_timer). No levanta alarma ni registra nada: eso
 * lo hace el hilo NIBP al ver nibp_hw_cut_pending() (o lo que haya exigido nibp_hw_rail_off() /
 * nibp_control_emergency_stop() en una parada normal). */
void nibp_hw_cut(void);

#endif /* NIBP_HW_H_ */
