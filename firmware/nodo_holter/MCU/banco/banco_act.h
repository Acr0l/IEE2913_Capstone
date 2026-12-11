#ifndef BANCO_ACT_H_
#define BANCO_ACT_H_

/* ============================================================================
 *  banco_act.h — Actuadores de presión en el banco: riel P0.09, bomba (PWM0, P1.11) y válvula (PWM2, P0.10).
 *
 *  A diferencia de nibp_hw.c (producción), aquí NADA está fijo al compilar ni hay condiciones:
 *    - frecuencia y polaridad del PWM de cada actuador, y lógica de la válvula (NA o NC), son parámetros
 *      del dashboard (banco_params.h) y se aplican en caliente;
 *    - se acepta duty > 0 con el riel apagado (solo se marca el indicador BANCO_IND_ACT_SIN_RIEL);
 *    - no hay corte por comparador ni temporizador de 180 s (llegan en la fase de presión, como opción).
 *  Lo único automático es el punto de partida: al arrancar, riel, bomba y válvula quedan en BAJO.
 *
 *  Unidades: duty y % en décimas (0..1000 = 0..100,0 %).
 *  Válvula: "% sellado" es lo que importa neumáticamente; el duty ELÉCTRICO (fracción del periodo con el
 *  pulso activo) sale de la lógica: NA (energizada = sellada) -> duty = sellado; NC (energizada = abierta)
 *  -> duty = 1000 - sellado. "Válvula abierta" = 0 % sellado.
 *
 *  Solo contexto de hilo (el driver PWM no es seguro desde ISR). Serializado con un mutex interno.
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include "banco_codec.h"

/* Riel, bomba y válvula en BAJO, PWM con duty 0. Primera línea de main(). */
void banco_act_init(void);

int  banco_act_rail(bool on);
bool banco_act_rail_is_on(void);
/* ms que lleva encendido el riel (0 si está apagado). */
uint32_t banco_act_rail_on_ms(void);

int banco_act_pump(uint16_t duty_x10);
int banco_act_valve_seal(uint16_t seal_x10);
int banco_act_valve_duty(uint16_t duty_x10);   /* duty eléctrico crudo */

/* Bomba 0 y válvula abierta (según la lógica). No toca el riel. */
void banco_act_zero(void);

/* "Apagar y vaciar": cancela un vaciado anterior, bomba 0, válvula abierta. Con lógica NA corta el riel de
 * inmediato (sin energía la válvula NA queda abierta). Con NC deja el riel encendido el tiempo
 * BANCO_P_VACIADO_MS, con la válvula energizada (abierta), y después lo corta. Si el riel ya estaba apagado
 * con una válvula NC, no lo enciende: lo informa en el log. */
void banco_act_vent(void);

/* Bomba 0 (la política "parar bomba"). */
void banco_act_stop_pump(void);

/* Vuelve a aplicar bomba y válvula con la frecuencia, polaridad y lógica vigentes (tras cambiar un parámetro).
 * La válvula conserva su % sellado. */
void banco_act_reapply(void);

/* true si el riel está encendido o algún PWM tiene duty > 0. */
bool banco_act_any_active(void);

/* Bloque BANCO_ETAPA_ACT del estado. */
void banco_act_status(banco_wr_t *w);

#endif /* BANCO_ACT_H_ */
