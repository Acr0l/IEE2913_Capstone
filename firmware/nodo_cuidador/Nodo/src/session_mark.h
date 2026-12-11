#pragma once
#include <stdint.h>

// ============================================================
//  Marcas de inicio y fin del monitoreo en el serial del Nodo.
//
//  Para que MCU/python/log_serial.py corte solo el tramo de la sesión, sin marcadores manuales.
//  El Nodo imprime (siempre, con o sin modo prueba; son 2 líneas por sesión):
//      #SES,start,<id>          el Holter pasó de Reposo a monitoreo
//      #SES,start,<id>,late     primera vez que el Nodo ve el estado y la sesión YA estaba en curso
//                               (el Nodo se reinició, o se conectó tarde)
//      #SES,stop,<id>           el Holter volvió a Reposo
//  <id> = número de sesión de la SD del Holter (Slow_Telemetry bytes 20-23; 0 si no lo informa).
//
//  Lógica PURA (test/host la prueba). Solo cuenta un estado CONOCIDO: un corte del enlace BLE no es
//  un fin de sesión. Si al volver el enlace la sesión sigue (mismo id), no se marca nada; si mientras
//  tanto terminó, se marca stop; si terminó y empezó otra (id distinto), stop de la vieja y start de
//  la nueva.
// ============================================================

struct SessionMark {
    enum Ev : uint8_t { NONE = 0, START = 1, START_LATE = 2, STOP = 3 };

    int8_t   on = -1;     // -1 = aún no se conoce; 0 = Reposo; 1 = monitoreo
    uint32_t id = 0;      // id de la sesión en curso (si on == 1)

    // known: hay enlace y el Holter informa su estado. Devuelve hasta 2 eventos en ev[0..1]
    // (stop + start cuando cambió la sesión mientras no se veía). *stop_id = id de la sesión que terminó.
    int update(bool known, bool isOn, uint32_t newId, Ev ev[2], uint32_t* stop_id) {
        if (!known) return 0;
        int n = 0;
        if (on < 0) {
            on = isOn ? 1 : 0;
            id = newId;
            if (isOn) ev[n++] = START_LATE;
            return n;
        }
        if (on == 1 && (!isOn || (newId != 0 && id != 0 && newId != id))) {
            *stop_id = id;
            ev[n++] = STOP;
            on = 0;
        }
        if (on == 0 && isOn) {
            ev[n++] = START;
            on = 1;
        }
        if (isOn) id = newId;
        return n;
    }
};
