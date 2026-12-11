#ifndef BANCO_UI_H_
#define BANCO_UI_H_

/* ============================================================================
 *  banco_ui.h — Interfaz del banco: LED rojo (P1.06, alias alarmled) y buzzer pasivo (P1.04, PWM1, alias buzzer0).
 *  Los botones SW1/SW2 son de banco_io.c. El LED azul cuelga de VCC (hardware): se prueba con BANCO_OP_VCC.
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include "banco_codec.h"

/* LED apagado y buzzer en silencio. */
void banco_ui_init(void);

int banco_ui_led(bool on);

/* Buzzer a `hz` (onda cuadrada al 50 %) durante `ms` (0 = hasta la próxima orden). hz = 0 lo silencia. */
int banco_ui_buzzer(uint16_t hz, uint16_t ms);

/* Silencio inmediato (PARO). */
void banco_ui_quiet(void);

void banco_ui_status(banco_wr_t *w);

#endif /* BANCO_UI_H_ */
