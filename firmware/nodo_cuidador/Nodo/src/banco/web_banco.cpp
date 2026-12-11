#include "web_banco.h"
#include "banco_estado.h"

#include <WiFi.h>
#include <esp_wifi.h>
#include <LittleFS.h>
#include <ESPAsyncWebServer.h>

// ============================================================
//  Servidor del Nodo de banco. Los eventos del WebSocket corren en la tarea de AsyncTCP (Núcleo 1) y no
//  bloquean: una orden que no cabe en la cola se responde de inmediato con rc BANCO_RC_NODO a ese cliente.
//  Task_Banco_WS difunde a cada cliente por separado: uno que no lee (pestaña congelada) se salta y, si sigue
//  así WS_STALL_MS, se cierra; los demás no se frenan.
// ============================================================

#define WS_MAX_CLIENTS   4
#define WS_SLOTS         8
#define WS_STALL_MS      5000

static AsyncWebServer s_server(80);
static AsyncWebSocket s_ws("/ws");

// Clientes vivos (ids) y desde cuándo cada uno no puede recibir. Lo tocan la tarea de AsyncTCP (alta/baja) y la
// de difusión: sección crítica corta.
static uint32_t     s_ids[WS_SLOTS];
static uint32_t     s_fullSince[WS_SLOTS];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t     s_lastKa = 0;

static void slot_add(uint32_t id) {
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < WS_SLOTS; i++) {
        if (s_ids[i] == 0) { s_ids[i] = id; s_fullSince[i] = 0; break; }
    }
    portEXIT_CRITICAL(&s_mux);
}

static void slot_remove(uint32_t id) {
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < WS_SLOTS; i++) {
        if (s_ids[i] == id) { s_ids[i] = 0; s_fullSince[i] = 0; }
    }
    portEXIT_CRITICAL(&s_mux);
}

// Respuesta sintética solo al cliente que mandó la orden.
static void reply_fail(AsyncWebSocketClient* client, const WsToBle& cmd) {
    if (cmd.len < 2 || cmd.data[0] == 0) return;
    uint8_t msg[1 + 5];
    msg[0] = BANCO_CH_RESP;
    banco_nodo_fail_resp(cmd, &msg[1]);
    client->binary(reinterpret_cast<const char*>(msg), sizeof(msg));
}

static void on_ws(AsyncWebSocket* server, AsyncWebSocketClient* client, AwsEventType type, void* arg,
                  uint8_t* data, size_t len) {
    switch (type) {
        case WS_EVT_CONNECT:
            Serial.printf("[banco WS] Cliente #%u conectado\n", client->id());
            slot_add(client->id());
            server->cleanupClients(WS_MAX_CLIENTS);
            break;
        case WS_EVT_DISCONNECT:
            Serial.printf("[banco WS] Cliente #%u desconectado\n", client->id());
            slot_remove(client->id());
            break;
        case WS_EVT_DATA: {
            const AwsFrameInfo* info = static_cast<const AwsFrameInfo*>(arg);
            if (info == nullptr || !info->final || info->index != 0 || info->len != len) return;   // solo mensajes enteros

            if (info->opcode == WS_TEXT) {
                // Keepalive "k": a lo sumo uno cada BANCO_KA_MIN_GAP_MS hacia el Holter (aunque haya varias pestañas).
                if (len == 1 && data[0] == 'k' && millis() - s_lastKa >= BANCO_KA_MIN_GAP_MS) {
                    s_lastKa = millis();
                    WsToBle ka;
                    ka.len = 2;
                    ka.noResp = true;
                    ka.data[0] = 0;
                    ka.data[1] = BANCO_OP_KEEPALIVE;
                    (void)xQueueSend(g_toBle, &ka, 0);
                }
                return;
            }
            if (info->opcode != WS_BINARY || len < 2 || len > BANCO_CMD_MAX) return;

            WsToBle cmd;
            cmd.len = (uint8_t)len;
            cmd.noResp = false;
            memcpy(cmd.data, data, len);
            if (!banco_link_snapshot().connected) {
                reply_fail(client, cmd);
                return;
            }
            // PARO pasa adelante de cualquier orden pendiente.
            const BaseType_t ok = (cmd.data[1] == BANCO_OP_PARO) ? xQueueSendToFront(g_toBle, &cmd, 0)
                                                                  : xQueueSend(g_toBle, &cmd, 0);
            if (ok != pdTRUE) reply_fail(client, cmd);
            break;
        }
        default:
            break;
    }
}

// Envía a cada cliente que pueda recibir; cierra al que lleva WS_STALL_MS sin poder.
static void broadcast(const uint8_t* buf, size_t len, bool isText) {
    uint32_t ids[WS_SLOTS];
    portENTER_CRITICAL(&s_mux);
    memcpy(ids, s_ids, sizeof(ids));
    portEXIT_CRITICAL(&s_mux);

    for (int i = 0; i < WS_SLOTS; i++) {
        if (ids[i] == 0) continue;
        AsyncWebSocketClient* c = s_ws.client(ids[i]);
        if (c == nullptr) continue;
        if (c->queueIsFull()) {
            portENTER_CRITICAL(&s_mux);
            if (s_ids[i] == ids[i] && s_fullSince[i] == 0) s_fullSince[i] = millis() | 1U;
            const bool stalled = s_ids[i] == ids[i] && s_fullSince[i] != 0 && millis() - s_fullSince[i] > WS_STALL_MS;
            portEXIT_CRITICAL(&s_mux);
            if (stalled) {
                Serial.printf("[banco WS] Cliente #%lu no lee hace %d s: se cierra\n", (unsigned long)ids[i], WS_STALL_MS / 1000);
                c->close();
            }
            continue;
        }
        portENTER_CRITICAL(&s_mux);
        if (s_ids[i] == ids[i]) s_fullSince[i] = 0;
        portEXIT_CRITICAL(&s_mux);
        // La librería copia el mensaje: los punteros a char evitan la sobrecarga sin const de uint8_t*.
        if (isText) c->text(reinterpret_cast<const char*>(buf), len);
        else        c->binary(reinterpret_cast<const char*>(buf), len);
    }
}

static void wsTask(void*) {
    static BleToWs m;
    static uint8_t out[1 + BANCO_NOTIFY_MAX];
    uint32_t lastJson = 0;

    for (;;) {
        if (xQueueReceive(g_toWs, &m, pdMS_TO_TICKS(50)) == pdTRUE) {
            g_wsClients = s_ws.count();
            if (s_ws.count() > 0) {
                out[0] = m.ch;
                memcpy(&out[1], m.data, m.len);
                broadcast(out, 1U + m.len, false);
            }
        }

        if (millis() - lastJson >= BANCO_NODO_JSON_MS) {
            lastJson = millis();
            g_wsClients = s_ws.count();
            if (s_ws.count() == 0) continue;
            const NodoLink l = banco_link_snapshot();
            char json[256];
            char rssi[8];
            if (l.rssiValid) snprintf(rssi, sizeof(rssi), "%d", l.rssi);
            else             snprintf(rssi, sizeof(rssi), "null");
            const int n = snprintf(json, sizeof(json),
                "{\"t\":\"nodo\",\"enlace\":%s,\"holter\":\"%s\",\"rssi\":%s,\"mtu\":%u,\"caidas\":%lu,"
                "\"descartados\":%lu,\"clientes\":%lu,\"heap\":%lu,\"uptime_s\":%lu}",
                l.connected ? "true" : "false", l.mac, rssi, (unsigned)l.mtu, (unsigned long)l.drops,
                (unsigned long)g_toWsDropped, (unsigned long)g_wsClients, (unsigned long)ESP.getFreeHeap(),
                (unsigned long)(millis() / 1000));
            if (n > 0 && n < (int)sizeof(json)) broadcast((const uint8_t*)json, (size_t)n, true);
        }
    }
}

void web_banco_start() {
    if (!LittleFS.begin(true)) {
        Serial.println("[banco web] ERROR: no se pudo montar LittleFS (¿falta pio run -e banco -t uploadfs?)");
    }
    WiFi.mode(WIFI_AP);
    WiFi.softAP(BANCO_AP_SSID, BANCO_AP_PASSWORD, BANCO_AP_CHANNEL);
    WiFi.setTxPower(WIFI_POWER_17dBm);
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
    Serial.printf("[banco web] AP \"%s\" en http://%s\n", BANCO_AP_SSID, WiFi.softAPIP().toString().c_str());

    s_ws.onEvent(on_ws);
    s_server.addHandler(&s_ws);
    s_server.serveStatic("/", LittleFS, "/").setDefaultFile("index.html").setCacheControl("no-cache");
    s_server.onNotFound([](AsyncWebServerRequest* r) { r->send(404, "text/plain", "No encontrado"); });
    s_server.begin();

    xTaskCreatePinnedToCore(wsTask, "Banco_WS", 6144, nullptr, 2, nullptr, 1);
}
