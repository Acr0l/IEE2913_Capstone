#ifndef STATE_MACHINE_H_
#define STATE_MACHINE_H_

#include "telemetry.h"

/* ============================================================
 *  Máquina de estados global (EMB-5). Estados:
 *    Reposo -> Adquisición ECG -> Adquisición Presión ->
 *    Descarga de manguito -> (vuelve a Adquisición ECG)
 *  con transiciones excepcionales hacia Falla y Apagado seguro
 *  desde cualquier estado.
 *
 *  Session_Control (BLE, write) mueve Reposo <-> Adquisición ECG, a través de session.c, que además
 *  maneja VCC, la hora, el OLED y la SD.
 *  El Hilo de Control NIBP mueve Adquisición ECG -> NIBP -> Descarga
 *  -> Adquisición ECG según el horario día/noche (rtc_time.c).
 * ============================================================ */

void state_machine_init(void);

/* Transición explícita, valida y aplica efectos colaterales (detener
 * actuadores en Falla/Apagado seguro, marcar timestamp, notificar). */
void state_machine_set(system_state_t new_state);

system_state_t state_machine_get(void);

/* true si en el estado dado el muestreo de ECG (y su hilo de Análisis)
 * debe estar activo. Criterio ÚNICO para state_machine.c, ecg_analysis.c,
 * watchdog.c y ui_oled.c. FALLA incluye ECG: una falla de
 * bomba/válvula/sobrepresión solo suspende el Hilo NIBP, no debe cortar el
 * registro de 24 h. */
bool state_machine_is_acquiring(system_state_t s);

/* Al final del arranque: deja constancia de la causa del reset y la borra (la causa que se informa
 * en #BOOT se lee antes, en diag_init()). El Holter siempre arranca en Reposo: no reanuda sesiones. */
void state_machine_finish_boot(void);

/* Handlers de eventos externos */
void state_machine_on_critical_fault(void);
/* Batería crítica: pide el Apagado Seguro a session.c (cierre ordenado y corte de VCC). */
void state_machine_on_low_battery(void);

#endif /* STATE_MACHINE_H_ */
