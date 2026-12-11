#ifndef BANCO_IO_H_
#define BANCO_IO_H_

/* ============================================================================
 *  banco_io.h — Botones de la placa de interfaz en el banco: SW1 (P1.01) y SW2 (P1.02).
 *
 *  Estado en vivo y contador de pulsaciones (bloque BANCO_ETAPA_IO) para probar el cableado. Además, si el
 *  parámetro BANCO_P_PARO_LOCAL está en "Sí", mantener cualquiera de los dos BANCO_P_PARO_LOCAL_MS pide un PARO
 *  (banco_core_paro_local()): es un PARO manual, igual que el botón del dashboard.
 *
 *  SW1 usa la configuración del devicetree (pull-up interno, activo en bajo). SW2 toma la resistencia interna
 *  y la polaridad de los parámetros BANCO_P_SW2_PULL y BANCO_P_SW2_ACTIVO, que se aplican en caliente
 *  (banco_io_reapply). Al cambiar, el log informa el nivel real del pin.
 *
 *  LED rojo y buzzer: banco_ui.c.
 * ============================================================================ */

#include "banco_codec.h"

void banco_io_init(void);
void banco_io_status(banco_wr_t *w);

/* Vuelve a leer BANCO_P_SW2_PULL y BANCO_P_SW2_ACTIVO y reconfigura SW2 si cambiaron. Hilo del núcleo. */
void banco_io_reapply(void);

#endif /* BANCO_IO_H_ */
