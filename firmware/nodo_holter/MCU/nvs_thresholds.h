#ifndef NVS_THRESHOLDS_H_
#define NVS_THRESHOLDS_H_

#include <stdint.h>
#include <stdbool.h>

/* ============================================================
 *  Umbrales de alarma configurables desde el Modo Técnico del
 *  Nodo Cuidador (característica Threshold_Setup, ver
 *  Nodo/src/holter_protocol.h y Nodo/src/alarm_table.cpp:
 *  payload = [alarm_code u8][value f32 LE]).
 *
 *  Hay seis umbrales y todos son ENTEROS (el valor viaja como f32, pero un valor con decimales se
 *  rechaza). Rango por alarma (la misma tabla está en el Nodo):
 *
 *    0x01 taquicardia   60-250 lpm      defecto 120
 *    0x02 bradicardia   20-100 lpm      defecto  40
 *    0x03 PAS alta      80-250 mmHg     defecto 180
 *    0x04 PAD alta      30-150 mmHg     defecto 110
 *    0x05 PAS baja      40-120 mmHg     defecto  90
 *    0x11 batería baja   5-50 %         defecto  15
 *
 *  Orden entre umbrales: bradicardia < taquicardia y PAS baja < PAS alta (estricto).
 *
 *  Por la MISMA característica y con las mismas reglas (valor entero, rango, persistencia en flash) viajan los
 *  PARÁMETROS DEL MODO TÉCNICO de la sección de presión (códigos TECH_* de app_config.h, 0x40..0x46):
 *
 *    0x40 polaridad del pin de la válvula   0 / 1          defecto NIBP_VALVE_PWM_INVERTED
 *    0x41 umbral sistólico                  30-95 %        defecto 70
 *    0x42 umbral diastólico                 30-95 %        defecto 65
 *    0x43 calibración: mV en el cero        0-3000 mV      defecto  80
 *    0x44 calibración: mV del punto alto    20-3300 mV     defecto 350   (>= cero + TECH_CAL_MIN_SPAN_MV)
 *    0x45 calibración: mmHg del punto alto  50-300 mmHg    defecto 190
 *    0x46 intervalo de presión de día       5, 6, 10, 12, 15, 20, 30 o 60 min   defecto 15
 *
 *  Viven en g_tech; el hilo NIBP los lee al empezar cada ciclo (nibp_control.c).
 *
 *  Shadowing en RAM: se leen una vez
 *  desde NVS en el boot y viven en variables globales; toda evaluación
 *  de alarmas consulta solo la copia en RAM. Las escrituras a NVS son
 *  asíncronas y ocurren solo cuando llega un umbral nuevo válido, para
 *  no introducir latencia en el hilo de Análisis (250 Hz).
 *
 *  Versión de esquema: NVS guarda un registro de versión. Si falta o no coincide con
 *  THRESHOLD_SCHEMA_VERSION, los umbrales guardados se ignoran (y se borran): valen los valores por
 *  defecto hasta que el Modo Técnico escriba otros.
 * ============================================================ */

typedef struct {
	float hr_tachy_bpm;
	float hr_brady_bpm;
	float sbp_high_mmhg;
	float dbp_high_mmhg;
	float sbp_low_mmhg;
	float batt_low_pct;
} alarm_thresholds_t;

extern alarm_thresholds_t g_thresholds; /* shadow en RAM, solo lectura fuera de este módulo */

/* Parámetros del Modo Técnico (todos enteros guardados como float, igual que los umbrales). */
typedef struct {
	float valve_inverted;     /* 0 = pin de la válvula normal, 1 = invertido */
	float sbp_ratio_pct;      /* umbral sistólico, % de la amplitud máxima */
	float dbp_ratio_pct;      /* umbral diastólico, % de la amplitud máxima */
	float cal_zero_mv;        /* recta del sensor: mV con 0 mmHg */
	float cal_span_mv;        /* recta del sensor: mV del punto alto */
	float cal_span_mmhg;      /* recta del sensor: mmHg del punto alto */
	float nibp_period_min;    /* intervalo entre mediciones de día, min */
} tech_params_t;

extern tech_params_t g_tech;   /* shadow en RAM, solo lectura fuera de este módulo */

/* Pendiente vigente de la recta del sensor de presión, mV por mmHg (> 0 siempre: la validación lo garantiza). */
float nvs_tech_mv_per_mmhg(void);

void nvs_thresholds_init(void);

/* Indicador de sesión sin cierre ordenado. session.c lo graba como "activa" al iniciar el monitoreo
 * y como "inactiva" al detenerlo (parada normal o Apagado Seguro). Si al arrancar sigue en "activa",
 * la sesión anterior se interrumpió (watchdog, fallo fatal, corte de energía): el Holter NO la
 * reanuda, arranca en Reposo, y solo lo informa (bit SF_INTERRUPTED de Slow_Telemetry).
 * nvs_session_interrupted_at_boot() es el valor leído ANTES de este arranque. store() no escribe
 * flash si el valor no cambió. */
bool nvs_session_interrupted_at_boot(void);
void nvs_session_store(bool active);

/* Marca del supervisor del watchdog (reset_diag.c): qué checkpoint venció antes de dejar expirar el WDT.
 * Respaldo en flash de la marca en GPREGRET2, por si el reinicio del WDT no conservara ese registro.
 * store() escribe de inmediato (síncrono, unos ms; el WDT da ~1,5 s); take() la lee y la borra (0 = había
 * una); clear() la borra. Sin NVS montado devuelven -ENODEV / no hacen nada. */
int nvs_reset_mark_store(uint8_t mark);
int nvs_reset_mark_take(uint8_t *mark);
void nvs_reset_mark_clear(void);

/* Aplica un nuevo umbral o parámetro técnico recibido por BLE (Threshold_Setup):
 * actualiza la RAM inmediatamente y encola la escritura a flash en el
 * hilo de baja prioridad "Escritura Flash" (ver nvs_thresholds.c).
 * Devuelve 0 si se aplicó, o -EINVAL si el código no existe, el valor es NaN, no es entero,
 * está fuera de rango, o rompe el orden con su pareja (bradicardia < taquicardia, PAS baja < PAS alta, punto
 * alto de la calibración >= cero + TECH_CAL_MIN_SPAN_MV, intervalo que divide a una hora); en ese caso no se
 * modifica nada. Los valores leídos de flash al arrancar pasan por las mismas validaciones. */
int nvs_thresholds_set(uint8_t alarm_code, float value);

#endif /* NVS_THRESHOLDS_H_ */
