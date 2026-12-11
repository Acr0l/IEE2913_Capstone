#include "banco_param.h"
#include "banco_codec.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <errno.h>

/* ---- Los valores por defecto del banco son los de producción ---------------------------------------------
 * Si alguien cambia app_config.h y no la tabla (o al revés), el build se detiene aquí. */
#define BANCO_P_DEFINT_(id_, clave, tipo_, grupo_, def_, ...) BANCO_DEF_##clave = (int)(def_),
enum { BANCO_PARAMS(BANCO_P_DEFINT_) };
#undef BANCO_P_DEFINT_

BUILD_ASSERT(BANCO_DEF_BOMBA_HZ == NIBP_PUMP_PWM_HZ, "banco_params.h: BOMBA_HZ != NIBP_PUMP_PWM_HZ (app_config.h)");
BUILD_ASSERT(BANCO_DEF_VALV_HZ == NIBP_VALVE_PWM_HZ, "banco_params.h: VALV_HZ != NIBP_VALVE_PWM_HZ (app_config.h)");
/* Producción: válvula NA, energizada = sellada (lógica 0 del banco). */
BUILD_ASSERT((BANCO_DEF_VALV_POL != 0) == (NIBP_VALVE_PWM_INVERTED != 0),
	     "banco_params.h: VALV_POL no coincide con NIBP_VALVE_PWM_INVERTED (app_config.h)");
BUILD_ASSERT((BANCO_DEF_VALV_LOGICA == 0) == (NIBP_VALVE_ENERGIZED_SEALS == 1),
	     "banco_params.h: VALV_LOGICA no coincide con NIBP_VALVE_ENERGIZED_SEALS (app_config.h)");

/* Los de coma flotante se comparan escalados x 10000 (la comparación queda en enteros, constante de compilación). */
#define BANCO_X1E4_(v) ((long)((v) * 10000.0f + 0.5f))
#define BANCO_P_DEFX_(id_, clave, tipo_, grupo_, def_, ...) BANCO_DEFX_##clave = BANCO_X1E4_(def_),
enum { BANCO_PARAMS(BANCO_P_DEFX_) };
#undef BANCO_P_DEFX_
BUILD_ASSERT(BANCO_DEFX_PRS_CERO_MV == BANCO_X1E4_(NIBP_DC_ZERO_MV),
	     "banco_params.h: PRS_CERO_MV != NIBP_DC_ZERO_MV (app_config.h)");
BUILD_ASSERT(BANCO_DEFX_PRS_MV_MMHG == BANCO_X1E4_(NIBP_DC_MV_PER_MMHG),
	     "banco_params.h: PRS_MV_MMHG != NIBP_DC_MV_PER_MMHG (app_config.h)");
BUILD_ASSERT(BANCO_DEFX_BATT_RELACION == BANCO_X1E4_(BATTERY_DIVIDER_RATIO),
	     "banco_params.h: BATT_RELACION != BATTERY_DIVIDER_RATIO (app_config.h)");

static float values[BANCO_PARAM_N];
static struct k_spinlock lock;

void banco_param_init(void)
{
	banco_param_defaults();
}

void banco_param_defaults(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	for (uint16_t i = 0; i < banco_param_count; i++) {
		values[i] = banco_param_defs[i].def;
	}
	k_spin_unlock(&lock, key);
}

float banco_param_get(uint16_t id)
{
	const int i = banco_param_index(id);

	if (i < 0) {
		return 0.0f;
	}
	k_spinlock_key_t key = k_spin_lock(&lock);
	const float v = values[i];

	k_spin_unlock(&lock, key);
	return v;
}

int banco_param_set(uint16_t id, float v, float *applied)
{
	const int i = banco_param_index(id);

	if (i < 0) {
		return -ENOENT;
	}

	float n;

	if (!banco_param_normalize(&banco_param_defs[i], v, &n)) {
		return -EINVAL;
	}
	k_spinlock_key_t key = k_spin_lock(&lock);

	values[i] = n;
	k_spin_unlock(&lock, key);
	if (applied != NULL) {
		*applied = n;
	}
	return 0;
}
