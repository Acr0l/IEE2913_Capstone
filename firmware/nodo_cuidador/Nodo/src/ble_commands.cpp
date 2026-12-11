#include "ble_commands.h"
#include "alarm_table.h"

static HolterChars s_chars;

void commands_bind(const HolterChars& chars) {
    s_chars = chars;
}

// Los comandos que quedaron en cola cuando se perdió el enlace ya no se
// ejecutan (el cuidador no los espera al reconectar): se descartan y se
// informa el fallo.
void commands_drain_pending() {
    GattWriteRequest req;
    while (xQueueReceive(g_gattWriteQueue, &req, 0) == pdTRUE) {
        Serial.println("[BLE] WARN: comando GATT descartado (sin conexión con el Holter)");
        telemetry_report_cmd(req.type, false, CmdReason::EXPIRED);
    }
}

void commands_process(const GattWriteRequest& req) {
    // Un comando que esperó demasiado en la cola ya no se ejecuta.
    if ((uint32_t)(millis() - req.enq_ms) > GATT_WRITE_MAX_AGE_MS) {
        Serial.println("[BLE] WARN: comando GATT descartado por antigüedad");
        telemetry_report_cmd(req.type, false, CmdReason::EXPIRED);
        return;
    }

    NimBLERemoteCharacteristic* target = nullptr;
    switch (req.type) {
        case GattWriteType::ALARM_ACK:       target = s_chars.alarmAck;       break;
        case GattWriteType::THRESHOLD_SETUP: target = s_chars.thresholdSetup; break;
        case GattWriteType::SESSION_CONTROL: target = s_chars.sessionControl; break;
        default: break;
    }

    if (target == nullptr) {
        Serial.println("[BLE] WARN: escritura GATT descartada (característica no disponible)");
        telemetry_report_cmd(req.type, false, CmdReason::UNAVAILABLE);
        return;
    }

    // writeValue() de NimBLE 1.4.3 solo devuelve éxito/fallo, sin el código ATT
    // del rechazo: cualquier fallo se informa como REJECTED. Por eso el Nodo
    // valida antes de encolar (web_server.cpp).
    bool ok = target->writeValue(req.payload, req.len, /*response=*/true);
    if (!ok) {
        Serial.println("[BLE] WARN: escritura GATT falló");
        telemetry_report_cmd(req.type, false, CmdReason::REJECTED);
        return;
    }

    // Invariante: una alarma confirmada con ACK sale de la lista local en cuanto
    // la escritura GATT se confirma; si no, el banner del dashboard no
    // desaparecería. OJO: el Holter NO vuelve a notificar una condición que sigue
    // activa (alarm_manager.h: una condición sostenida no repite la notificación);
    // solo lo hace cuando la condición se limpia y reaparece. Para que una alarma
    // confirmada pero aún activa no desaparezca por completo, el dashboard la
    // muestra aparte como "confirmada, sigue activa" a partir de fault_flags
    // (FAULT_BIT_*) y electrode_status, que sí reflejan lo activo en el Holter.
    if (req.type == GattWriteType::ALARM_ACK && req.len >= 1) {
        if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            telemetry_remove_alarm(req.payload[0]);
            xSemaphoreGive(g_telemetryMutex);
        } else {
            Serial.println("[BLE] WARN: mutex ocupado; la alarma confirmada sigue en la lista local");
        }
    }

    // Un umbral aceptado por el Holter pasa a ser el valor "conocido" con el
    // que el Nodo comprueba el orden entre umbrales (alarm_table.cpp).
    if (req.type == GattWriteType::THRESHOLD_SETUP && req.len >= 5) {
        float value;
        memcpy(&value, &req.payload[1], sizeof(float));
        alarm_threshold_set_known(req.payload[0], (int)value);
    }

    telemetry_report_cmd(req.type, true, CmdReason::NONE);
}
