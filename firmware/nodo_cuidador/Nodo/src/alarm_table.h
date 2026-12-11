#pragma once
#include <Arduino.h>
#include "holter_protocol.h"

// ============================================================
//  Tabla única de alarmas del Nodo: nombre, unidad y, para las que tienen
//  umbral configurable, rango entero y valor por defecto del informe
//  (Tablas XVIII y XIX). La sirve GET /api/alarms (el dashboard no duplica
//  nombres ni rangos) y es la base de la validación de /api/threshold.
//
//  En la MISMA tabla van los PARÁMETROS del Modo Técnico de la sección de
//  presión (param = true; códigos TECH_* 0x40..0x46 de holter_protocol.h):
//  polaridad de la válvula, umbrales fijos del método oscilométrico, recta
//  mV/mmHg del sensor e intervalo de medición. No son alarmas (nunca llegan
//  por la característica Alarms): comparten con los umbrales el envío
//  (Threshold_Setup), la validación y la memoria del último valor enviado.
//
//  Tabla espejo en el Holter (MCU/nvs_thresholds.c): mantener en sincronía.
//  Todos los valores son ENTEROS.
// ============================================================

struct AlarmInfo {
    uint8_t     code;
    const char* name;
    const char* unit;       // "" si no tiene umbral
    bool        editable;   // tiene umbral (o valor) configurable
    int16_t     min;        // solo si editable
    int16_t     max;
    int16_t     def;        // valor por defecto (el mismo del Holter)
    bool        param;      // parámetro del Modo Técnico, no una alarma
    const char* help;       // texto de ayuda para el Modo Técnico (nullptr = ninguno)
    int16_t     divides;    // si > 0: el valor debe dividir exactamente a este número
};

#define ALARM_TABLE_SIZE 20
extern const AlarmInfo kAlarmTable[ALARM_TABLE_SIZE];

// nullptr si el código no existe.
const AlarmInfo* alarm_find(uint8_t code);

// Debe llamarse una vez (telemetry_init): carga los "últimos umbrales conocidos"
// desde la NVS del Nodo (namespace "holter_thr") y, para los que no estén
// guardados o estén fuera de rango, los valores por defecto del informe.
void alarm_table_init();

// Últimos valores de umbral que el Nodo sabe que tiene el Holter: los que él
// mismo le envió con éxito (persistidos en NVS, así sobreviven a un reinicio
// del Nodo) y, para el resto, los defaults. El Holter guarda los suyos en su
// propia NVS y no hay forma de leerlos, así que esto es una MEMORIA del Nodo,
// no una lectura: sirve para comprobar el orden entre umbrales antes de enviar
// y para mostrar el "último valor enviado" en el Modo Técnico. Puede quedar
// vieja si otro cliente cambió un valor o el Holter volvió a sus defaults; el
// Holter igualmente rechaza lo inválido (defensa final).
int  alarm_threshold_known(uint8_t code);
void alarm_threshold_set_known(uint8_t code, int value);   // persiste en NVS si cambió

// Vuelve a los defaults y borra lo guardado. Se llama cuando el Nodo se
// conecta a un Holter distinto del que conocía (otra MAC): sus umbrales no
// tienen por qué coincidir.
void alarm_table_reset_known();

enum class ThrCheck : uint8_t { OK, NOT_EDITABLE, NOT_INTEGER, OUT_OF_RANGE, ORDER };

// Valida un umbral o un parámetro del Modo Técnico antes de enviarlo. Con resultado != OK deja en msg el
// texto para el cuidador (sin comillas: se inserta en un JSON a mano).
ThrCheck alarm_threshold_check(uint8_t code, float value, char* msg, size_t msgLen);
