#include "heartbeat.h"
#include "shared_state.h"

// ============================================================
//  Task_Heartbeat (Núcleo 0, prioridad baja)
//
//  Vigila que la telemetría lenta (1 Hz, Slow_Telemetry) siga
//  llegando desde el Holter. Si transcurren más de HEARTBEAT_TIMEOUT_MS
//  sin un paquete nuevo, levanta localmente la alarma 0x15 (pérdida
//  prolongada de comunicación) para que el dashboard la muestre, sin
//  depender de que el propio Holter la reporte (si el enlace está caído,
//  el Holter tampoco puede avisar).
//
//  Si desde el arranque del Nodo nunca llegó un paquete, el plazo se cuenta
//  desde el arranque de esta tarea: un Nodo que no logra ver al Holter
//  también debe avisar.
//
//  Además maneja el LED de estado del enlace BLE.
//
//  Corre con vTaskDelay(1000 ms), análogo al mecanismo de
//  Heartbeat descrito para el Holter (Sección "Hardware,
//  Firmware y Robustez Embebida" del informe).
// ============================================================

#define HEARTBEAT_PERIOD_MS  1000

// LED indicador de conexión BLE al Holter. GPIO 34 NO sirve para esto:
// en el ESP32 (WROOM-32), los pines 34/35/36/39 son solo-entrada (no
// tienen driver de salida en el silicio), así que digitalWrite() no
// tendría ningún efecto físico. Se usa GPIO 25 en su lugar: de
// propósito general, no es pin de arranque (strapping) y no está en
// uso por ningún otro periférico del proyecto.
#define BLE_STATUS_LED_PIN 25

static void heartbeatTask(void* /*param*/) {
    const uint32_t startMs = millis();

    for (;;) {
        bool bleConnected = false;

        if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            uint32_t now = millis();
            uint32_t lastRx = g_telemetry.last_slow_rx_ms;
            bleConnected = g_telemetry.connected;

            uint32_t reference = (lastRx != 0) ? lastRx : startMs;
            bool timedOut = (now - reference) > HEARTBEAT_TIMEOUT_MS;

            if (timedOut) {
                telemetry_add_alarm(ALM_PERDIDA_COMMS);
            } else {
                // Si se restableció la comunicación, se retira la alarma
                // local (0x15) del listado de alarmas activas.
                telemetry_remove_alarm(ALM_PERDIDA_COMMS);
            }

            xSemaphoreGive(g_telemetryMutex);
        }

        // Fuera del mutex: solo actualiza el pin físico, sin retenerlo
        // tomado más tiempo del necesario.
        digitalWrite(BLE_STATUS_LED_PIN, bleConnected ? HIGH : LOW);

        vTaskDelay(pdMS_TO_TICKS(HEARTBEAT_PERIOD_MS));
    }
}

void heartbeat_start() {
    pinMode(BLE_STATUS_LED_PIN, OUTPUT);
    digitalWrite(BLE_STATUS_LED_PIN, LOW); // apagado hasta la primera conexión BLE

    xTaskCreatePinnedToCore(
        heartbeatTask,
        "Heartbeat",
        2048,
        nullptr,
        1,      // prioridad baja
        nullptr,
        0       // Núcleo 0, junto a Task_BLE_Client
    );
}
