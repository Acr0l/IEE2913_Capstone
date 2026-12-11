#ifndef BANCO_CORE_H_
#define BANCO_CORE_H_

/* ============================================================================
 *  banco_core.h — Hilo núcleo del banco: ejecuta las órdenes, publica el estado y aplica la política ante la
 *  pérdida del enlace.
 *
 *  Regla: el hilo núcleo nunca bloquea más de unos ms. Lo que tarda (microSD, I2C, lazos de presión) corre en
 *  su propio hilo o workqueue y le informa el resultado; así una etapa colgada no detiene a las demás ni al PARO.
 *
 *  Pérdida del enlace (parámetro BANCO_P_POLITICA_ENLACE: mantener / parar bomba / apagar y vaciar):
 *    - BLE: se cayó la conexión con el Nodo de banco;
 *    - keepalive: el BLE sigue pero el dashboard dejó de mandar keepalive por más de BANCO_P_KA_PLAZO_MS
 *      (pestaña cerrada, WiFi caído, teléfono con la pantalla apagada). Se aplica una vez por pérdida.
 *  Solo actúa si hay actuadores activos; la pérdida queda registrada en el estado (bloque SYS) igual.
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>

void banco_core_init(void);

/* Orden recibida por BLE ([seq][op][args]). Copia los datos. 0 = encolada; -ENOMEM cola llena. Desde el
 * callback de escritura GATT. */
int banco_core_post(const uint8_t *cmd, uint8_t len);

/* Keepalive del dashboard (desde el callback GATT, sin pasar por la cola). */
void banco_core_keepalive(void);

/* Subió o cayó el enlace BLE (callbacks de conexión). */
void banco_core_link(bool up);

/* PARO pedido con un botón de la placa (banco_io.c). Seguro desde una workqueue. */
void banco_core_paro_local(void);

/* Algo cambió: publicar el estado cuanto antes (seguro desde ISR). */
void banco_core_status_dirty(void);

#endif /* BANCO_CORE_H_ */
