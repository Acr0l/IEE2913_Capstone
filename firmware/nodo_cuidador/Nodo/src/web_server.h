#pragma once
#include <Arduino.h>

// Inicializa LittleFS, arranca el Access Point local, registra las
// rutas HTTP/WebSocket y lanza Task_WS_Broadcaster pineada al
// Núcleo 1.
void web_server_start();
