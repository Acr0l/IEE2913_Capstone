#pragma once
#include <stdint.h>

// ============================================================
//  Detección de huecos en el ECG (sin dependencias de Arduino/FreeRTOS, para
//  poder probarla en el PC: ver test/test_ecg_gap.cpp).
//
//  Hay dos contadores:
//   - el del Nodo: +1 por paquete recibido; un salto = el Nodo descartó paquetes
//     (cola llena) o se vació la cola.
//   - el del Holter (u16 al final de Fast_Telemetry): +1 por paquete enviado; un
//     salto = el Holter perdió continuidad del muestreo o el paquete se perdió en
//     el aire (coexistencia WiFi/BLE). Es el único que ve esas pérdidas.
// ============================================================

// Contador del Nodo (32 bits): `last` = 0 significa "aún no hay paquete previo".
static inline bool ecg_node_seq_gap(uint32_t last, uint32_t cur) {
    return last != 0 && cur != last + 1U;
}

// Contador del Holter (16 bits, módulo 65536). `hasPrev` = hubo un paquete previo con contador.
static inline bool ecg_mcu_seq_gap(bool hasPrev, uint16_t last, uint16_t cur) {
    return hasPrev && (uint16_t)(cur - last) != 1U;
}
