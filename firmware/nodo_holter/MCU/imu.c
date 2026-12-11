#include "imu.h"
#include <zephyr/logging/log.h>
#include <string.h>

LOG_MODULE_REGISTER(imu, LOG_LEVEL_INF);

/* ============================================================================
 *  imu.c — STUB seguro (ver imu.h).
 *
 *  El IMU no está implementado en hardware, por lo que su lógica se mantiene
 *  INACTIVA a propósito. Este archivo existe únicamente para que reactivarlo sea
 *  un cambio acotado el día que haya sensor: 1) habilitar el nodo real en el
 *  overlay (ver "holterimu", status = "disabled"), 2) reemplazar el cuerpo de
 *  imu_read() por las llamadas al driver de Zephyr, y 3) leerlo desde ecg_analysis.c
 *  (hay que agregar entonces #include "imu.h") y escribirlo en la SD con el tipo de
 *  trama 6 que reserva sd_format.h (12 B por muestra). Ningún llamador real invoca
 *  estas funciones.
 * ============================================================================ */

static bool warned_once;

void imu_init(void)
{
	LOG_INF("IMU: módulo compilado pero INACTIVO (sin hardware integrado aún); "
		"ver imu.h / ecg_analysis.c para reactivarlo");
}

void imu_read(int16_t axes[IMU_AXES])
{
	memset(axes, 0, IMU_AXES * sizeof(int16_t));

	if (!warned_once) {
		LOG_WRN("imu_read() llamado pero el IMU está deshabilitado: "
			"se devuelven ceros (stub)");
		warned_once = true;
	}
}
