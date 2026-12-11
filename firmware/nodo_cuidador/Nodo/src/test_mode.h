#pragma once
#include <stdint.h>
#include <stddef.h>

// ============================================================
//  Modo prueba del Nodo (validación cuantitativa: PROTOCOLO_VALIDACION.md §5 y §8.2).
//
//  Lógica PURA (sin Arduino ni FreeRTOS): la prueba en el PC (test/host) la usa tal cual.
//  El modo NO es un build aparte: va siempre compilado y se ENCIENDE en tiempo de ejecución
//  cuando el dashboard abierto con ?test=1 manda un ping por el WebSocket ("p,<id>"). Se
//  APAGA solo si pasan TEST_MODE_TIMEOUT_MS sin pings (se cerró la pestaña o se abrió el
//  dashboard sin ?test=1). Apagado, el modo no deja rastro: no imprime nada extra por serial y el
//  JSON del WebSocket no lleva ningún campo de prueba.
//
//  Escritores: el ping llega por la tarea de AsyncTCP; lo leen el callback BLE (tarea host de
//  NimBLE) y Task_WS_Broadcaster. Son dos palabras de 32 bits: lectura y escritura atómicas en
//  el ESP32; una lectura que cae justo en el borde del plazo solo adelanta o atrasa un paquete.
// ============================================================

#define TEST_MODE_TIMEOUT_MS 10000

struct TestModeCtl {
    volatile uint32_t last_ping_ms = 0;
    volatile uint32_t seen = 0;   // hubo al menos un ping desde el arranque

    void on_ping(uint32_t nowMs) {
        last_ping_ms = nowMs;
        seen = 1;
    }
    bool active(uint32_t nowMs) const {
        return seen != 0 && (uint32_t)(nowMs - last_ping_ms) < TEST_MODE_TIMEOUT_MS;
    }
};

// Ping del navegador: exactamente "p,<id>" con id decimal de 1 a 9 dígitos (sin signo, sin
// espacios). true y *id si lo es. Cualquier otro texto no es un ping (y se ignora).
static inline bool test_parse_ping(const uint8_t* d, size_t n, uint32_t* id) {
    if (d == nullptr || n < 3 || n > 11 || d[0] != 'p' || d[1] != ',') return false;
    uint32_t v = 0;
    for (size_t i = 2; i < n; i++) {
        if (d[i] < '0' || d[i] > '9') return false;
        v = v * 10u + (uint32_t)(d[i] - '0');
    }
    *id = v;
    return true;
}
