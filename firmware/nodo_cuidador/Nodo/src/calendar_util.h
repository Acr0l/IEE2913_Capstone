#pragma once
#include <stdint.h>
#include "holter_protocol.h"

// ============================================================
//  Validación de la hora de inicio que envía el navegador. El Nodo no
//  guarda hora propia: solo comprueba que sea una fecha/hora de calendario
//  real dentro del rango que acepta el Holter y la reenvía en Session_Control.
// ============================================================

static inline bool calendar_is_leap(int y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static inline bool calendar_time_valid(int year, int month, int day,
                                       int hour, int minute, int second) {
    static const uint8_t kDays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (year < SESSION_YEAR_MIN || year > SESSION_YEAR_MAX) return false;
    if (month < 1 || month > 12) return false;
    int dim = kDays[month - 1];
    if (month == 2 && calendar_is_leap(year)) dim = 29;
    if (day < 1 || day > dim) return false;
    return hour >= 0 && hour < 24 && minute >= 0 && minute < 60 && second >= 0 && second < 60;
}
