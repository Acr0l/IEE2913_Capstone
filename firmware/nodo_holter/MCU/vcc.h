#ifndef VCC_H_
#define VCC_H_

#include <stdbool.h>

/* ============================================================================
 *  vcc.h — Alimentación conmutada del dominio VCC (P0.13, alias vccen, activo en alto).
 *
 *  Cuelgan de este VCC el OLED, el DS3231, el ADS1115, la microSD y el LED azul de la interfaz (P1.00 solo
 *  conmuta el divisor de batería). El AD8232 NO: en la PCB está siempre alimentado desde su riel analógico
 *  (+3.3VA_ECG, LDO MCP1700 + Q12); en Reposo el firmware simplemente no lo lee (SAADC detenido, lead-off
 *  desconectado). Con el pin en bajo ningún periférico del dominio responde: es el estado de Reposo.
 *
 *  Quién lo maneja: SOLO session.c, que lo enciende al iniciar el monitoreo y lo apaga al final de
 *  la parada, cuando ya desmontó la SD, apagó el OLED y suspendió I2C y SPI (y dejó desconectados los
 *  GPIO que llegan a esos chips, para no alimentarlos por los diodos ESD).
 *
 *  El estado del pin tras un reset (incluido el del watchdog) no está garantizado: por eso
 *  vcc_init() lo baja como PRIMERA acción de main(). TODO-CONFIRM con una medición: estado de P0.13
 *  tras un reset y tras un watchdog, y corriente con VCC apagado.
 *
 *  En la DK (nrf52840dk) P0.13 es el LED1 (activo en bajo): no corta nada real, solo permite probar
 *  la secuencia.
 * ============================================================================ */

/* Configura P0.13 como salida en bajo (VCC apagado). */
void vcc_init(void);

void vcc_on(void);
void vcc_off(void);
bool vcc_is_on(void);

#endif /* VCC_H_ */
