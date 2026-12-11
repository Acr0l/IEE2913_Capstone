#ifndef BANCO_PARAMS_H_
#define BANCO_PARAMS_H_

/* ============================================================================
 *  banco_params.h — Tabla ÚNICA de parámetros del banco (C puro).
 *
 *  El dashboard NO la duplica: la pide al Holter con BANCO_OP_PARAM_INFO (nombre, unidad, rango, valor por
 *  defecto y opciones) y arma el panel solo. Agregar un parámetro = una línea aquí y usarlo en el firmware.
 *
 *  El rango [min, max] es el LÍMITE FÍSICO o de representación (p. ej. la portadora PWM del nRF52840 no baja
 *  de ~4 Hz), no una protección: dentro del rango todo se acepta.
 *
 *  Los valores por defecto son los de producción (app_config.h). banco_param.c comprueba al compilar que
 *  coinciden (BUILD_ASSERT), así que "valores de producción" en el dashboard es exactamente lo que corre en
 *  un paciente.
 *
 *  X(id, CLAVE, tipo, grupo, def, min, max, "nombre", "unidad", "opciones")
 *    id: estable (el dashboard guarda presets por id). No reutilizar un id borrado.
 * ============================================================================ */

#include "banco_proto.h"

#define BANCO_PARAMS(X) \
	/* ---- Sistema ---------------------------------------------------------------------------------- */ \
	X(1,  POLITICA_ENLACE, BANCO_PTYPE_ENUM, BANCO_GRUPO_SYS, 2.0f, 0.0f, 2.0f,                            \
	  "Al perder el enlace", "", "Mantener|Parar bomba|Apagar y vaciar")                                   \
	X(2,  KA_PLAZO_MS,     BANCO_PTYPE_INT,  BANCO_GRUPO_SYS, 3000.0f, 500.0f, 60000.0f,                   \
	  "Plazo sin keepalive del dashboard", "ms", "")                                                       \
	X(3,  ESTADO_MS,       BANCO_PTYPE_INT,  BANCO_GRUPO_SYS, 500.0f, 100.0f, 5000.0f,                     \
	  "Periodo del estado", "ms", "")                                                                      \
	X(4,  LOG_NIVEL,       BANCO_PTYPE_ENUM, BANCO_GRUPO_SYS, 3.0f, 1.0f, 4.0f,                            \
	  "Nivel del log por BLE", "", "Error|Aviso|Info|Debug")                                               \
	X(5,  PARO_LOCAL,      BANCO_PTYPE_ENUM, BANCO_GRUPO_SYS, 1.0f, 0.0f, 1.0f,                            \
	  "PARO con SW1 o SW2 mantenido", "", "No|Sí")                                                         \
	X(6,  PARO_LOCAL_MS,   BANCO_PTYPE_INT,  BANCO_GRUPO_SYS, 1000.0f, 200.0f, 10000.0f,                   \
	  "Tiempo mantenido para el PARO local", "ms", "")                                                     \
	/* SW2 (P1.02): EXCEPCIÓN a "por defecto = producción". La placa de interfaz deja la línea de SW2 en      \
	 * ~1,5 V con el pull-up interno (13 kΩ): hay ~10 kΩ a GND en la interfaz, o sea SW2 armado hacia 3,3 V. \
	 * Por eso el banco arranca sin resistencia interna y activo en alto (9 dic). Producción sigue con        \
	 * pull-up y activo en bajo (holter_common.dtsi) hasta confirmar el cableado. */                          \
	X(7,  SW2_PULL,        BANCO_PTYPE_ENUM, BANCO_GRUPO_SYS, 0.0f, 0.0f, 2.0f,                            \
	  "SW2: resistencia interna del pin", "", "Ninguna|Pull-up|Pull-down")                                 \
	X(8,  SW2_ACTIVO,      BANCO_PTYPE_ENUM, BANCO_GRUPO_SYS, 1.0f, 0.0f, 1.0f,                            \
	  "SW2 presionado deja el pin en", "", "0 V (botón a GND)|3,3 V (botón a 3,3 V)")                      \
	/* ---- Actuadores --------------------------------------------------------------------------------- */ \
	X(20, BOMBA_HZ,        BANCO_PTYPE_FLOAT, BANCO_GRUPO_ACT, 100.0f, 4.0f, 100000.0f,                    \
	  "Frecuencia PWM de la bomba", "Hz", "")                                                              \
	X(21, BOMBA_POL,       BANCO_PTYPE_ENUM, BANCO_GRUPO_ACT, 0.0f, 0.0f, 1.0f,                            \
	  "Polaridad PWM de la bomba", "", "Normal|Invertida")                                                 \
	X(22, VALV_HZ,         BANCO_PTYPE_FLOAT, BANCO_GRUPO_ACT, 10.0f, 4.0f, 100000.0f,                     \
	  "Frecuencia PWM de la válvula", "Hz", "")                                                            \
	X(23, VALV_POL,        BANCO_PTYPE_ENUM, BANCO_GRUPO_ACT, 1.0f, 0.0f, 1.0f,                            \
	  "Polaridad PWM de la válvula", "", "Normal|Invertida")                                               \
	X(24, VALV_LOGICA,     BANCO_PTYPE_ENUM, BANCO_GRUPO_ACT, 0.0f, 0.0f, 1.0f,                            \
	  "Lógica de la válvula", "", "NA: energizada = sellada|NC: energizada = abierta")                     \
	X(25, VACIADO_MS,      BANCO_PTYPE_INT,  BANCO_GRUPO_ACT, 5000.0f, 0.0f, 120000.0f,                    \
	  "Válvula abierta antes de cortar el riel (apagar y vaciar)", "ms", "")                               \
	/* ---- Sensores --------------------------------------------------------------------------------- */ \
	X(40, PRS_CERO_MV,     BANCO_PTYPE_FLOAT, BANCO_GRUPO_SEN, 80.0f, 0.0f, 3600.0f,                       \
	  "Cero del sensor de presión (DC a 0 mmHg)", "mV", "")                                                \
	X(41, PRS_MV_MMHG,     BANCO_PTYPE_FLOAT, BANCO_GRUPO_SEN, 1.4211f, 0.1f, 100.0f,                      \
	  "Pendiente del sensor de presión", "mV/mmHg", "")                                                    \
	X(42, BATT_RELACION,   BANCO_PTYPE_FLOAT, BANCO_GRUPO_SEN, 3.0f, 1.0f, 20.0f,                          \
	  "Relación del divisor de batería (pack / pin)", "", "")

/* Identificadores simbólicos: BANCO_P_POLITICA_ENLACE = 1, ... */
enum {
#define BANCO_P_ENUM_(id, clave, ...) BANCO_P_##clave = (id),
	BANCO_PARAMS(BANCO_P_ENUM_)
#undef BANCO_P_ENUM_
};

/* Cantidad de parámetros (constante de compilación). */
#define BANCO_P_COUNT_(...) + 1
enum { BANCO_PARAM_N = 0 BANCO_PARAMS(BANCO_P_COUNT_) };
#undef BANCO_P_COUNT_

typedef struct {
	uint16_t    id;
	uint8_t     tipo;
	uint8_t     grupo;
	float       def, min, max;
	const char *nombre;
	const char *unidad;
	const char *opciones;
} banco_param_def_t;

#endif /* BANCO_PARAMS_H_ */
