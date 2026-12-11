#ifndef BANCO_SEN_H_
#define BANCO_SEN_H_

/* ============================================================================
 *  banco_sen.h — Señales analógicas del banco por el SAADC: ECG (AD8232, AIN7), presión DC (AIN0) y presión AC
 *  (AIN5), más el lead-off del AD8232 (LO+ P1.13, LO- P1.15).
 *
 *  Muestreo propio y simple (no es saadc_stream.c de producción): un hilo de baja prioridad despierta a fs Hz,
 *  dispara una conversión en modo scan de los canales pedidos (14 bit, sobremuestreo x16 en burst, ganancia 1/6
 *  con la referencia interna: 0..3,6 V) y espera su fin. Las muestras salen por STREAM y quedan en un anillo
 *  que lee banco_sd.c para grabar un .BIN real.
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>
#include "banco_codec.h"

#define BANCO_SEN_RING   2048U   /* muestras por canal (8 s a 250 Hz) */

void banco_sen_init(void);

/* Arranca (o reconfigura) el muestreo. -EINVAL si fs o mask no son válidos. */
int banco_sen_start(uint16_t fs, uint8_t mask);
void banco_sen_stop(void);
bool banco_sen_running(void);
uint16_t banco_sen_fs(void);
uint8_t banco_sen_mask(void);
uint8_t banco_sen_per_msg_now(void);

/* Media DC del último medio segundo, en mV (NAN si el canal no corre o todavía no hay dato). */
float banco_sen_pdc_mv(void);

/* Anillo de muestras (códigos de 14 bit; 0 en los canales que no corren). `head` cuenta muestras desde el arranque
 * (no se reinicia al dar la vuelta): las muestras válidas son las de los índices [head - BANCO_SEN_RING, head). */
uint32_t banco_sen_head(void);
/* Copia la muestra `idx` (índice absoluto). false si ya se sobrescribió o todavía no existe. */
bool banco_sen_get(uint32_t idx, uint16_t *ecg, uint16_t *pdc, uint16_t *pac, bool *leadoff);

void banco_sen_status(banco_wr_t *w);

#endif /* BANCO_SEN_H_ */
