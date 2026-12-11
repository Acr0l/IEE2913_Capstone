#ifndef BANCO_BLE_H_
#define BANCO_BLE_H_

/* ============================================================================
 *  banco_ble.h — Servidor GATT del banco (servicio 9c9b0001-..., ver banco_proto.h).
 *
 *  - Se anuncia como "Holter-BANCO" con una dirección propia (la de fábrica con un byte cambiado): el Nodo de
 *    producción, que reconecta por la MAC guardada, no lo encuentra; y el Nodo de banco no ve al Holter de
 *    producción.
 *  - CMD (write con y sin respuesta): KEEPALIVE se atiende en el acto; el resto va a la cola del hilo núcleo.
 *  - RESP, STATUS, STREAM y LOG (notify): a lo sumo BANCO_BLE_INFLIGHT notificaciones sin confirmar, para no
 *    agotar los buffers ATT (con el enlace lento, lo que no tiene permiso se descarta; RESP espera un poco).
 *  - Mismos parámetros de conexión que producción (BLE_CONN_*, app_config.h) y MTU grande.
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/kernel.h>

void banco_ble_init(void);

bool     banco_ble_connected(void);
uint16_t banco_ble_mtu(void);

/* true si ahora se puede notificar por el canal: enlace, suscripción, MTU >= BANCO_MIN_ATT_MTU y permiso libre. */
bool banco_ble_ready_for(uint8_t ch);

/* Notifica `len` bytes por el canal BANCO_CH_*. Espera hasta `wait` un permiso. 0 = enviado; -ENOTCONN sin
 * enlace o sin suscripción; -EMSGSIZE no cabe en el MTU; -EAGAIN sin permiso a tiempo; otro negativo: pila BLE. */
/* Notificaciones que se pueden enviar ya (permisos libres). */
uint32_t banco_ble_free(void);

int banco_ble_send(uint8_t ch, const uint8_t *data, uint16_t len, k_timeout_t wait);

/* Notificaciones descartadas por falta de permiso o MTU (diagnóstico). */
uint32_t banco_ble_dropped(void);

#endif /* BANCO_BLE_H_ */
