#ifndef BANCO_ALIM_H_
#define BANCO_ALIM_H_

/* ============================================================================
 *  banco_alim.h — Dominios de alimentación que el banco enciende por separado:
 *    - VCC conmutado P0.13 (vcc.c): OLED, DS3231, ADS1115, microSD y LED azul de la interfaz.
 *    - P1.00: divisor de batería (y VDD del ADS1115 si la placa lo conmuta).
 *    - Riel de actuadores P0.09: lo maneja banco_act.c (aquí solo se informa en el estado).
 *
 *  Apagar VCC sigue el orden de producción (session.c) para no alimentar los chips por los diodos ESD de sus
 *  pines: bus I2C suspendido (pines desconectados), SPI suspendido y CS desconectado, y recién entonces VCC.
 *  No se exige nada antes: se puede cortar VCC en cualquier estado (es una prueba más).
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include "banco_codec.h"

/* P1.00 en bajo; SPI de la microSD suspendido y CS desconectado (VCC nace apagado, vcc_init()). */
void banco_alim_init(void);

int  banco_alim_vcc(bool on);
bool banco_alim_vcc_is_on(void);
int  banco_alim_batt_div(bool on);
bool banco_alim_batt_div_is_on(void);

/* Bloque BANCO_ETAPA_ALIM del estado. */
void banco_alim_status(banco_wr_t *w);

#endif /* BANCO_ALIM_H_ */
