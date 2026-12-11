#include "alarm_table.h"
#include <math.h>
#include <stdio.h>
#include <Preferences.h>

// code, nombre, unidad, editable, min, max, por defecto, [parámetro técnico, ayuda, divide a]
const AlarmInfo kAlarmTable[ALARM_TABLE_SIZE] = {
    { ALM_TAQUICARDIA,       "Taquicardia",                       "lpm",  true,   60, 250, 120, false, nullptr, 0 },
    { ALM_BRADICARDIA,       "Bradicardia",                       "lpm",  true,   20, 100,  40, false, nullptr, 0 },
    { ALM_SBP_ALTA,          "PAS alta",                          "mmHg", true,   80, 250, 180, false, nullptr, 0 },
    { ALM_DBP_ALTA,          "PAD alta",                          "mmHg", true,   30, 150, 110, false, nullptr, 0 },
    { ALM_SBP_BAJA,          "Hipotensión (PAS baja)",            "mmHg", true,   40, 120,  90, false, nullptr, 0 },
    { ALM_LEAD_OFF,          "Electrodo desconectado (lead-off)", "",     false,   0,   0,   0, false, nullptr, 0 },
    { ALM_BATERIA_BAJA,      "Batería baja",                      "%",    true,    5,  50,  15, false, nullptr, 0 },
    { ALM_MALA_CALIDAD,      "Mala calidad de señal",             "",     false,   0,   0,   0, false, nullptr, 0 },
    { ALM_SOBREPRESION,      "Sobrepresión (presión máxima)",     "",     false,   0,   0,   0, false, nullptr, 0 },
    { ALM_FALLA_ACTUADOR,    "Falla del sistema de actuación (la presión no subió)", "", false, 0, 0, 0, false, nullptr, 0 },
    { ALM_PERDIDA_COMMS,     "Pérdida de comunicación",           "",     false,   0,   0,   0, false, nullptr, 0 },
    { ALM_MANGA_PRESURIZADA, "Manga presurizada > 180 s",         "",     false,   0,   0,   0, false, nullptr, 0 },
    { ALM_FALLA_SD,          "Falla de SD",                       "",     false,   0,   0,   0, false, nullptr, 0 },
    // ---- Parámetros del Modo Técnico (sección de presión). Mismos rangos y valores por defecto que
    //      MCU/nvs_thresholds.c. El Holter los aplica desde el siguiente ciclo de presión. ----
    { TECH_VALVE_INVERTED,  "Válvula: polaridad del pin",          "",     true,    0,    1,   1, true,
      "0 = normal (pin en alto sella), 1 = invertida (pin en bajo sella)", 0 },
    { TECH_SBP_RATIO_PCT,   "Oscilométrico: umbral sistólico",     "%",    true,   30,   95,  70, true,
      "% de la amplitud máxima donde se lee la PAS", 0 },
    { TECH_DBP_RATIO_PCT,   "Oscilométrico: umbral diastólico",    "%",    true,   30,   95,  65, true,
      "% de la amplitud máxima donde se lee la PAD", 0 },
    { TECH_CAL_ZERO_MV,     "Presión: mV en el cero (0 mmHg)",     "mV",   true,    0, 3000,  80, true,
      "Extremo bajo de la recta mV/mmHg. El cero real se mide solo en cada ciclo", 0 },
    { TECH_CAL_SPAN_MV,     "Presión: mV del punto alto",          "mV",   true,   20, 3300, 350, true,
      "mV del sensor a la presión del punto alto", 0 },
    { TECH_CAL_SPAN_MMHG,   "Presión: mmHg del punto alto",        "mmHg", true,   50,  300, 190, true,
      "Presión real a la que el sensor entrega los mV del punto alto", 0 },
    { TECH_NIBP_PERIOD_MIN, "Presión: intervalo de día",           "min",  true,    5,   60,  15, true,
      "Cada cuánto se mide de día (y siempre, si el Holter no tiene hora): 5, 6, 10, 12, 15, 20, 30 o 60", 60 },
};

const AlarmInfo* alarm_find(uint8_t code) {
    for (size_t i = 0; i < ALARM_TABLE_SIZE; i++) {
        if (kAlarmTable[i].code == code) return &kAlarmTable[i];
    }
    return nullptr;
}

// ------------------------------------------------------------
//  Últimos umbrales conocidos. Los lee Task_async_tcp (validación) y los
//  escribe Task_BLE_Client (tras una escritura exitosa): spinlock corto.
// ------------------------------------------------------------
static int16_t   s_known[ALARM_TABLE_SIZE];
static portMUX_TYPE s_knownMux = portMUX_INITIALIZER_UNLOCKED;

// Persistencia en la NVS del Nodo: una clave por alarma, "t<código en hex>".
#define THR_NVS_NAMESPACE "holter_thr"

static void thr_key(uint8_t code, char* key, size_t n) {
    snprintf(key, n, "t%02X", code);
}

void alarm_table_init() {
    int16_t loaded[ALARM_TABLE_SIZE];
    Preferences prefs;
    const bool open = prefs.begin(THR_NVS_NAMESPACE, /*readOnly=*/false);   // false = lo crea si no existe

    for (size_t i = 0; i < ALARM_TABLE_SIZE; i++) {
        loaded[i] = kAlarmTable[i].def;
        if (!open || !kAlarmTable[i].editable) continue;
        char key[8];
        thr_key(kAlarmTable[i].code, key, sizeof(key));
        const int16_t v = prefs.getShort(key, kAlarmTable[i].def);
        if (v >= kAlarmTable[i].min && v <= kAlarmTable[i].max) loaded[i] = v;   // fuera de rango: se ignora
    }
    if (open) prefs.end();
    else Serial.println("[alarm_table] WARN: sin NVS; umbrales conocidos = defaults");

    portENTER_CRITICAL(&s_knownMux);
    for (size_t i = 0; i < ALARM_TABLE_SIZE; i++) s_known[i] = loaded[i];
    portEXIT_CRITICAL(&s_knownMux);
}

void alarm_table_reset_known() {
    Preferences prefs;
    if (prefs.begin(THR_NVS_NAMESPACE, false)) {
        prefs.clear();
        prefs.end();
    }
    portENTER_CRITICAL(&s_knownMux);
    for (size_t i = 0; i < ALARM_TABLE_SIZE; i++) s_known[i] = kAlarmTable[i].def;
    portEXIT_CRITICAL(&s_knownMux);
    Serial.println("[alarm_table] Holter distinto: umbrales conocidos vueltos a los defaults");
}

static int index_of(uint8_t code) {
    for (size_t i = 0; i < ALARM_TABLE_SIZE; i++) {
        if (kAlarmTable[i].code == code) return (int)i;
    }
    return -1;
}

int alarm_threshold_known(uint8_t code) {
    int i = index_of(code);
    if (i < 0 || !kAlarmTable[i].editable) return -1;
    portENTER_CRITICAL(&s_knownMux);
    int v = s_known[i];
    portEXIT_CRITICAL(&s_knownMux);
    return v;
}

void alarm_threshold_set_known(uint8_t code, int value) {
    int i = index_of(code);
    if (i < 0 || !kAlarmTable[i].editable) return;
    bool changed;
    portENTER_CRITICAL(&s_knownMux);
    changed = (s_known[i] != (int16_t)value);
    s_known[i] = (int16_t)value;
    portEXIT_CRITICAL(&s_knownMux);

    // La escritura a flash va FUERA de la sección crítica (puede tardar milisegundos).
    if (!changed) return;
    Preferences prefs;
    if (prefs.begin(THR_NVS_NAMESPACE, false)) {
        char key[8];
        thr_key(code, key, sizeof(key));
        prefs.putShort(key, (int16_t)value);
        prefs.end();
    }
}

// ------------------------------------------------------------
//  Validación previa al envío.
// ------------------------------------------------------------
ThrCheck alarm_threshold_check(uint8_t code, float value, char* msg, size_t msgLen) {
    const AlarmInfo* a = alarm_find(code);
    if (a == nullptr || !a->editable) {
        snprintf(msg, msgLen, "Ese código no tiene un valor configurable");
        return ThrCheck::NOT_EDITABLE;
    }
    if (!isfinite(value)) {
        snprintf(msg, msgLen, "Ingrese un número");
        return ThrCheck::NOT_INTEGER;
    }
    if (value != floorf(value)) {
        snprintf(msg, msgLen, "No acepta decimales");
        return ThrCheck::NOT_INTEGER;
    }
    if (value < a->min || value > a->max) {
        snprintf(msg, msgLen, "Fuera de rango (%d a %d %s)", a->min, a->max, a->unit);
        return ThrCheck::OUT_OF_RANGE;
    }

    const int v = (int)value;
    if (a->divides > 0 && (v <= 0 || (a->divides % v) != 0)) {
        snprintf(msg, msgLen, "Debe dividir a %d (5, 6, 10, 12, 15, 20, 30 o 60 min)", a->divides);
        return ThrCheck::OUT_OF_RANGE;
    }
    switch (code) {
        // Recta del sensor de presión: el punto alto queda al menos TECH_CAL_MIN_SPAN_MV sobre el cero.
        case TECH_CAL_ZERO_MV: {
            int other = alarm_threshold_known(TECH_CAL_SPAN_MV);
            if (v + TECH_CAL_MIN_SPAN_MV > other) {
                snprintf(msg, msgLen, "El cero debe quedar al menos %d mV bajo el punto alto (%d mV)",
                         TECH_CAL_MIN_SPAN_MV, other);
                return ThrCheck::ORDER;
            }
            break;
        }
        case TECH_CAL_SPAN_MV: {
            int other = alarm_threshold_known(TECH_CAL_ZERO_MV);
            if (v < other + TECH_CAL_MIN_SPAN_MV) {
                snprintf(msg, msgLen, "El punto alto debe quedar al menos %d mV sobre el cero (%d mV)",
                         TECH_CAL_MIN_SPAN_MV, other);
                return ThrCheck::ORDER;
            }
            break;
        }
        case ALM_BRADICARDIA: {
            int other = alarm_threshold_known(ALM_TAQUICARDIA);
            if (v >= other) {
                snprintf(msg, msgLen, "La bradicardia debe ser menor que la taquicardia (%d lpm)", other);
                return ThrCheck::ORDER;
            }
            break;
        }
        case ALM_TAQUICARDIA: {
            int other = alarm_threshold_known(ALM_BRADICARDIA);
            if (v <= other) {
                snprintf(msg, msgLen, "La taquicardia debe ser mayor que la bradicardia (%d lpm)", other);
                return ThrCheck::ORDER;
            }
            break;
        }
        case ALM_SBP_BAJA: {
            int other = alarm_threshold_known(ALM_SBP_ALTA);
            if (v >= other) {
                snprintf(msg, msgLen, "La PAS baja debe ser menor que la PAS alta (%d mmHg)", other);
                return ThrCheck::ORDER;
            }
            break;
        }
        case ALM_SBP_ALTA: {
            int other = alarm_threshold_known(ALM_SBP_BAJA);
            if (v <= other) {
                snprintf(msg, msgLen, "La PAS alta debe ser mayor que la PAS baja (%d mmHg)", other);
                return ThrCheck::ORDER;
            }
            break;
        }
        default:
            break;
    }
    return ThrCheck::OK;
}
