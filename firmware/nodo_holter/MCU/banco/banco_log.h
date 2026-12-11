#ifndef BANCO_LOG_H_
#define BANCO_LOG_H_

/* ============================================================================
 *  banco_log.h — Todo LOG_* del firmware de banco viaja también por BLE (característica LOG) y aparece en la
 *  consola del dashboard, sin cable USB. El USB CDC y RTT siguen funcionando igual.
 *
 *  Backend de log propio (como el de diag.c): formatea cada línea, la filtra por BANCO_P_LOG_NIVEL y la deja en
 *  una cola; banco_log_pump() (hilo núcleo) las notifica. Nunca bloquea al logger: si la cola está llena la
 *  línea se descarta y se cuenta (indicador BANCO_IND_SYS_LOG_PERDIDO).
 * ============================================================================ */

#include <stdint.h>

/* Envía por BLE hasta `max` líneas pendientes. Devuelve cuántas envió. */
int banco_log_pump(int max);

/* Líneas descartadas desde el arranque. */
uint32_t banco_log_dropped(void);

#endif /* BANCO_LOG_H_ */
