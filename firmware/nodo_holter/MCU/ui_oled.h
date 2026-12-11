#ifndef UI_OLED_H_
#define UI_OLED_H_

#include <stdint.h>
#include <stdbool.h>
#include "rtc_datetime.h"

/* ============================================================================
 *  ui_oled.h — "Workqueue Interfaz de Usuario": dashboard local en el OLED SSD1306.
 *
 *  La interfaz NO tiene botones ni buzzer: SW1 (P1.01), SW2 (P1.02), el buzzer (P1.04) y el LED rojo (P1.06)
 *  quedaron sin uso y sus pines inactivos (unused_pins.c, app_config.h). No hay pulsación larga, alarma manual
 *  ni pitido. El LED azul de la interfaz cuelga de VCC (hardware). La sesión se inicia y se detiene SOLO por
 *  BLE (Session_Control); no hay inicio desde el HMI.
 *
 *  Comportamiento:
 *    - El OLED cuelga del dominio VCC (vcc.h): en Reposo no tiene alimentación. Al iniciar la sesión se
 *      reinicializa por completo y muestra "Monitoreo iniciado" con la hora START_SPLASH_MS; después pasa a
 *      la pantalla normal: FC actual, % de batería, íconos de estado (bomba/válvula/electrodos, BLE) y el
 *      código de alarma si existe, refrescada a 1 Hz (MON-1). Marca "SD!" junto a la batería si la microSD falla.
 *    - La pantalla NO depende de ningún botón. Con OLED_ALWAYS_ON = 1 (app_config.h) queda encendida durante
 *      todo el monitoreo. Con 0 se apaga sola START_NORMAL_MS después del texto de inicio y se vuelve a
 *      encender OLED_DISPLAY_TIMEOUT_MS cada vez que se levanta una alarma.
 *    - Ante una alarma nueva (alarm_manager_raise) la pantalla se enciende (si estaba apagada) y muestra el
 *      código. No suena nada.
 *    - En Falla (SYS_STATE_FAULT) y en Apagado Seguro, el OLED muestra una pantalla fija dedicada.
 *    - Al detener la sesión se apaga antes de cortar VCC.
 *    - Bus I2C: el OLED tiene la MÁXIMA prioridad del bus (OLED > RTC >
 *      ADC de batería); cada operación que toca el bus se envuelve con
 *      i2c_bus_oled_lock()/unlock() (ver i2c_bus.h).
 *
 *  Toda la lógica de este módulo corre en una workqueue dedicada de baja
 *  prioridad (PRIO_UI_THREAD, ver app_config.h), separada del hilo de
 *  Análisis y del hilo de Control NIBP: un OLED lento o un I2C que se
 *  demore nunca introduce latencia en la adquisición en tiempo real.
 * ============================================================================ */

void ui_oled_init(void);

/* Llamado por session.c al iniciar el monitoreo, con VCC y el bus I2C ya activos: reinicializa el
 * OLED y muestra el texto de inicio con la hora programada. Asíncrono (corre en la workqueue de UI). */
void ui_oled_session_start(const rtc_datetime_t *t);

/* Llamado por session.c al detener el monitoreo, ANTES de suspender el bus y cortar VCC: apaga el OLED
 * y deja de tocar el bus. Bloquea hasta 2 s esperando la confirmación. */
void ui_oled_power_down(void);

/* Llamado por state_machine.c al entrar a SYS_STATE_FAULT: enciende el
 * OLED con una pantalla fija de falla (sin auto-apagado). Seguro de llamar
 * desde cualquier contexto de hilo. */
void ui_oled_show_fault(void);

/* Llamado por state_machine.c al entrar a SYS_STATE_SAFE_SHUTDOWN: muestra
 * un mensaje fijo de apagado seguro (sin refresco periódico, ya que el
 * sistema está a punto de perder alimentación). */
void ui_oled_show_shutdown(void);

/* Llamado por alarm_manager.c cada vez que se levanta una alarma NUEVA
 * (una vez por evento, ver alarm_manager.c): enciende el OLED si estaba apagado
 * y lo redibuja con el código. No bloqueante. */
void ui_oled_notify_alarm(uint8_t code);

#endif /* UI_OLED_H_ */
