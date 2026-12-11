#ifndef BANCO_PARAM_H_
#define BANCO_PARAM_H_

/* ============================================================================
 *  banco_param.h — Valores vigentes de los parámetros del banco (tabla en banco_params.h).
 *
 *  Viven en RAM: al reiniciar vuelven a los valores por defecto (los de producción). Los presets se
 *  guardan en el dashboard. Lectura y escritura seguras desde cualquier hilo (spinlock).
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include "banco_params.h"

void banco_param_init(void);

/* Valor vigente; el valor por defecto si el id no existe (no debería: los id salen de BANCO_P_*). */
float banco_param_get(uint16_t id);

/* Atajo para parámetros enteros y enumerados. */
static inline int32_t banco_param_get_i(uint16_t id)
{
	return (int32_t)banco_param_get(id);
}

/* Valida (banco_param_normalize) y guarda. 0 y *applied = valor guardado; -ENOENT id desconocido;
 * -EINVAL valor no finito. */
int banco_param_set(uint16_t id, float v, float *applied);

/* Todos a su valor por defecto. */
void banco_param_defaults(void);

#endif /* BANCO_PARAM_H_ */
