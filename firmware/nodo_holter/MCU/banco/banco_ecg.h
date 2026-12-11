#ifndef BANCO_ECG_H_
#define BANCO_ECG_H_

/* Análisis del ECG en el banco con la cadena de filtros y el detector de onda R de producción (ver banco_ecg.c). */

#include "banco_codec.h"
#include <stdbool.h>
#include <stdint.h>

void banco_ecg_init(void);
/* Reinicia filtros, detector y contadores. activo = el muestreo corre a 250 Hz con el canal ECG. Solo desde el hilo
 * de muestreo o con el muestreo detenido. */
void banco_ecg_reset(bool activo);
/* Procesa una muestra cruda (código 0..16383). Devuelve true si se detectó una onda R; *disp_code = ECG filtrado
 * (rama de telemetría) + 8192, *r_mark = BANCO_SEN_ECGR (0 o retraso + 1). */
bool banco_ecg_sample(uint16_t raw, bool leadoff, uint16_t *disp_code, uint8_t *r_mark);
void banco_ecg_status(banco_wr_t *w);

#endif
