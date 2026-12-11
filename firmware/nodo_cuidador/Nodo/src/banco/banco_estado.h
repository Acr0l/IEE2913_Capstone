#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "banco_nodo.h"

// ============================================================
//  Estado compartido del Nodo de banco.
//    g_toWs  : notificaciones del Holter -> tarea de difusión del WebSocket (productor: callbacks de NimBLE).
//    g_toBle : órdenes del navegador -> tarea BLE (productor: tarea de AsyncTCP).
//    g_link  : estado del enlace BLE (lo escribe la tarea BLE; lo lee la difusión para el JSON del Nodo).
// ============================================================

#define BANCO_TOWS_LEN   32
#define BANCO_TOBLE_LEN  16

struct NodoLink {
    bool     connected  = false;
    bool     rssiValid  = false;
    int8_t   rssi       = 0;
    uint16_t mtu        = 0;
    uint32_t drops      = 0;   // enlaces que se cayeron desde el arranque del Nodo
    char     mac[18]    = {0}; // dirección del Holter de banco conectado ("" sin enlace)
};

extern QueueHandle_t      g_toWs;
extern QueueHandle_t      g_toBle;
extern NodoLink           g_link;
extern portMUX_TYPE       g_linkMux;
extern volatile uint32_t  g_toWsDropped;   // notificaciones descartadas con la cola llena
extern volatile uint32_t  g_wsClients;

void banco_estado_init();

// Copia del estado del enlace (sección crítica corta).
NodoLink banco_link_snapshot();

// Encola una notificación hacia el WebSocket sin bloquear (callbacks de NimBLE). false si se descartó.
bool banco_to_ws(uint8_t ch, const uint8_t* data, size_t len);
