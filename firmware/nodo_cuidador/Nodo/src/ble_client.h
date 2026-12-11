#pragma once
#include <Arduino.h>

// Arranca la tarea Task_BLE_Client, pineada al Núcleo 0. La propia tarea
// inicializa NimBLE, carga la MAC guardada en NVS (si existe) y gestiona la
// conexión con el Holter.
void ble_client_start();
