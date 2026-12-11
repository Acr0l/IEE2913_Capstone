#include "banco_estado.h"

QueueHandle_t     g_toWs  = nullptr;
QueueHandle_t     g_toBle = nullptr;
NodoLink          g_link;
portMUX_TYPE      g_linkMux = portMUX_INITIALIZER_UNLOCKED;
volatile uint32_t g_toWsDropped = 0;
volatile uint32_t g_wsClients = 0;

void banco_estado_init() {
    g_toWs  = xQueueCreate(BANCO_TOWS_LEN, sizeof(BleToWs));
    g_toBle = xQueueCreate(BANCO_TOBLE_LEN, sizeof(WsToBle));
    if (g_toWs == nullptr || g_toBle == nullptr) {
        Serial.println("[banco] ERROR: sin memoria para las colas; reiniciando");
        delay(1000);
        ESP.restart();
    }
}

NodoLink banco_link_snapshot() {
    NodoLink l;
    portENTER_CRITICAL(&g_linkMux);
    l = g_link;
    portEXIT_CRITICAL(&g_linkMux);
    return l;
}

bool banco_to_ws(uint8_t ch, const uint8_t* data, size_t len) {
    BleToWs m;   // ~200 B en la pila: lo llaman la tarea host de NimBLE y la tarea BLE
    if (len > sizeof(m.data)) len = sizeof(m.data);
    m.ch  = ch;
    m.len = (uint8_t)len;
    memcpy(m.data, data, len);
    if (xQueueSend(g_toWs, &m, 0) != pdTRUE) {
        g_toWsDropped++;
        return false;
    }
    return true;
}
