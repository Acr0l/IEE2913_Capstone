// ============================================================
//  main_banco.cpp — Nodo de BANCO (env "banco": pio run -e banco -t upload && pio run -e banco -t uploadfs).
//
//  Puente transparente entre el dashboard de pruebas (http://192.168.4.1, AP "banco_g2") y el firmware de banco
//  del Holter (MCU, banco.conf). No es el Nodo Cuidador: no hay alarmas, sesión ni histórico. Ver banco_nodo.h.
//
//    Núcleo 0: Banco_BLE (prioridad 3)       — puente_ble.cpp
//    Núcleo 1: async_tcp, Banco_WS (prior. 2) — web_banco.cpp
// ============================================================

#include <Arduino.h>
#include "banco_estado.h"
#include "puente_ble.h"
#include "web_banco.h"

void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println();
    Serial.println("=== Nodo de BANCO — IEE2913 (pruebas de hardware, no es el Nodo Cuidador) ===");

    banco_estado_init();
    puente_ble_start();
    web_banco_start();
}

void loop() {
    static uint32_t last = 0;
    if (millis() - last > 10000) {
        last = millis();
        const NodoLink l = banco_link_snapshot();
        Serial.printf("[banco] enlace=%d mtu=%u caidas=%lu descartados=%lu clientes=%lu heap=%u\n", l.connected,
                      (unsigned)l.mtu, (unsigned long)l.drops, (unsigned long)g_toWsDropped,
                      (unsigned long)g_wsClients, ESP.getFreeHeap());
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
}
