#ifndef BANCO_SD_H_
#define BANCO_SD_H_

/* ============================================================================
 *  banco_sd.h — microSD del banco (spi1, dominio VCC), en un hilo propio de baja prioridad.
 *
 *  Cada orden es autónoma: enciende el SPI y el CS, inicializa la tarjeta, monta FAT, hace lo suyo, desmonta,
 *  desinicializa y deja el SPI suspendido con el CS desconectado (como storage_sd.c en Reposo). La respuesta la
 *  envía este hilo al terminar; mientras corre una orden, otra responde BANCO_RC_BUSY.
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include "banco_codec.h"

void banco_sd_init(void);

/* Encola una orden SD (BANCO_OP_SD_*). -EBUSY si ya hay una en curso; -EINVAL si los argumentos no sirven. */
int banco_sd_post(uint8_t seq, uint8_t op, const uint8_t *a, uint8_t na);

bool banco_sd_busy(void);

void banco_sd_status(banco_wr_t *w);

#endif /* BANCO_SD_H_ */
