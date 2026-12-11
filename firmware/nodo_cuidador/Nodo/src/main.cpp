// ============================================================
//  main.cpp — Nodo Cuidador (ESP32-WROOM-32, PlatformIO/Arduino)
//
//  Orquesta el arranque de los bloques descritos en el documento
//  de arquitectura de bajo nivel. Reparto real de tareas:
//
//    Núcleo 0: BLE_Client     (prioridad 3)  — ble_client.cpp
//              Heartbeat      (prioridad 1)  — heartbeat.cpp
//              (+ tarea host de NimBLE y controladores de radio)
//    Núcleo 1: async_tcp      (prioridad 3)  — servidor HTTP/WS asíncrono;
//                                              fijado a este núcleo con
//                                              -DCONFIG_ASYNC_TCP_RUNNING_CORE=1
//                                              en platformio.ini
//              WS_Broadcast   (prioridad 2)  — web_server.cpp
//              loopTask       (prioridad 1)  — loop() de Arduino, health-check
//
//  setup() únicamente inicializa el estado compartido y lanza las
//  tareas; toda la lógica vive en ellas.
// ============================================================

#include <Arduino.h>
#include "shared_state.h"
#include "ble_client.h"
#include "heartbeat.h"
#include "web_server.h"
#include "test_ble.h"

void setup() {
    Serial.begin(115200);
    delay(200); // margen para que el monitor serie enganche el puerto

    Serial.println();
    Serial.println("=== Nodo Cuidador — IEE2913 — arrancando ===");

    // 1) Estado compartido, mutex y colas. Debe existir ANTES de arrancar
    //    cualquier tarea que lo use.
    telemetry_init();
    test_ble_init();   // modo prueba (se enciende solo desde el dashboard con ?test=1; ver test_mode.h)

    // 2) Bloque BLE (Núcleo 0): cliente GATT hacia el Holter.
    ble_client_start();

    // 3) Bloque Heartbeat (Núcleo 0): watchdog de comunicación.
    heartbeat_start();

    // 4) Bloque WiFi + HTML (Núcleo 1): AP, servidor HTTP/WS,
    //    Task_WS_Broadcaster.
    web_server_start();

    Serial.println("=== Todas las tareas lanzadas ===");
}

void loop() {
    // Health-check liviano cada 10 s. Un heap libre que cae de forma
    // progresiva (en vez de mantenerse estable) delataría una fuga de memoria
    // en el WebSocket o en la serialización JSON.
    static uint32_t lastLog = 0;
    uint32_t now = millis();

    if (now - lastLog > 10000) {
        lastLog = now;
        bool connected = false;
        uint32_t lastRx = 0;
        if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            connected = g_telemetry.connected;
            lastRx    = g_telemetry.last_slow_rx_ms;
            xSemaphoreGive(g_telemetryMutex);
        }

        Serial.printf("[main] BLE conectado=%d, heap libre=%u, ECG descartados=%u, ultimo paquete lento hace %lu ms\n",
                      connected, ESP.getFreeHeap(), (unsigned)g_ecgDropped,
                      lastRx == 0 ? 0UL : (unsigned long)(now - lastRx));
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
}
