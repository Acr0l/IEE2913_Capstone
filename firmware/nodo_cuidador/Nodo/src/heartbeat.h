#pragma once
#include <Arduino.h>

// Arranca Task_Heartbeat (Núcleo 0, prioridad baja): vigila que la
// telemetría lenta (1 Hz) del Holter siga llegando.
void heartbeat_start();
