#ifndef LEAD_OFF_H_
#define LEAD_OFF_H_

/* GPIO de detección de electrodos sueltos (ECG-5: detección en < 2 s).
 * Se implementa por interrupción de flanco + debounce por software de
 * LEAD_OFF_DEBOUNCE_MS, corriendo en una workqueue dedicada de baja
 * latencia a PRIO_LEAD_OFF_WORK, separada de la workqueue del sistema para
 * no depender de cuánto trabajo tenga encolado la workqueue del sistema (ver
 * app_config.h y lead_off.c).
 *
 * Las señales LO+ / LO- salen del AD8232, que en la PCB está siempre alimentado (riel +3.3VA_ECG, no
 * VCC). En Reposo no se leen: los pines están DESCONECTADOS, sin interrupciones, y electrode_status
 * queda en 0. session.c los habilita al iniciar el monitoreo y los deshabilita al detenerlo. */

/* Crea la workqueue y los callbacks. Deja los pines desconectados. */
void lead_off_init(void);

/* Configura los pines como entradas, habilita las interrupciones y lee el estado actual. */
void lead_off_enable(void);

/* Deshabilita las interrupciones, desconecta los pines, deja electrode_status = 0 y da por
 * terminada la alarma 0x10. */
void lead_off_disable(void);

/* Vuelve a leer los pines (con el debounce): al cerrar la ventana de estabilización del ECG. */
void lead_off_reevaluate(void);

#endif /* LEAD_OFF_H_ */
