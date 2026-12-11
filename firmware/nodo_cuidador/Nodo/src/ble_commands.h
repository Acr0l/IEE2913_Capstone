#pragma once
#include <Arduino.h>
#include <NimBLEDevice.h>
#include "shared_state.h"

// ============================================================
//  Escrituras GATT hacia el Holter (ACK, umbrales y sesión).
//  Todo se ejecuta en Task_BLE_Client, que es la única que escribe al
//  Holter; el resultado real de cada comando queda en g_telemetry.
// ============================================================

// Características de escritura del Holter conectado (nullptr = ausente).
struct HolterChars {
    NimBLERemoteCharacteristic* alarmAck       = nullptr;
    NimBLERemoteCharacteristic* thresholdSetup = nullptr;
    NimBLERemoteCharacteristic* sessionControl = nullptr;
};

// Se llama en cada conexión nueva, tras descubrir las características.
void commands_bind(const HolterChars& chars);

// Ejecuta un comando de g_gattWriteQueue e informa su resultado.
void commands_process(const GattWriteRequest& req);

// Descarta (informando el fallo) los comandos que quedaron en cola sin enlace.
void commands_drain_pending();
