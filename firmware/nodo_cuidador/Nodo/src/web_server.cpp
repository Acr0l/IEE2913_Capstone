#include "web_server.h"
#include "config.h"
#include "shared_state.h"
#include "alarm_table.h"
#include "calendar_util.h"
#include "telemetry_json.h"
#include "test_ble.h"
#include "session_mark.h"
#include "ws_fanout.h"

#include <WiFi.h>
#include <esp_wifi.h>
#include <LittleFS.h>
#include <ESPAsyncWebServer.h>
#include <ArduinoJson.h>
#include <esp_timer.h>

// ============================================================
//  Bloque WiFi + HTML (Núcleo 1) — Sección III-A5 / Sección 5
//  del documento de arquitectura.
//
//  - Modo Access Point local (no depende de router externo).
//  - Servidor asíncrono con WebSocket para actualización suave
//    del dashboard (evita polling HTTP con parpadeo/latencia).
//  - Rutas HTTP de aplicación, todas bajo /api (POST, cuerpo JSON):
//      /api/ack        confirma una alarma
//      /api/threshold  cambia un umbral de alarma o un parámetro de presión (Modo Técnico, con PIN)
//      /api/session    inicia (con la hora del navegador) o detiene el monitoreo
//      /api/pin        valida el PIN del Modo Técnico
//      /api/sync       desde qué trama le falta el histórico de la SD al navegador
//      /api/sd_erase   borra los registros de la microSD del Holter (Reposo, con PIN)
//    y dos de lectura: GET /api/alarms (tabla de alarmas, rangos y umbrales) y
//    GET /api/config (opciones de seguridad que el dashboard necesita conocer)
//  - Task_WS_Broadcaster: cada WS_BROADCAST_PERIOD_MS toma el mutex, copia el
//    estado, vacía la cola de ECG, arma el JSON y lo envía. Desacopla la
//    cadencia de envío al navegador de la cadencia de llegada BLE.
// ============================================================

static AsyncWebServer s_server(80);
static AsyncWebSocket s_ws("/ws");

// Periodo de envío al navegador, alineado a la tasa de Fast_Telemetry
// (5 Hz -> 200 ms), según la Sección 5 del documento de arquitectura.
// El ECG no depende de este periodo para no perderse (viaja por una cola
// que se vacía completa en cada ciclo), pero subirlo aumentaría la latencia y
// haría el avance de la traza más a saltos.
#define WS_BROADCAST_PERIOD_MS 200


// Cuerpo máximo aceptado en los POST (los JSON de la API son de unas decenas de bytes).
#define POST_BODY_MAX 256

// ------------------------------------------------------------
//  Histórico de la SD hacia el navegador (mensajes binarios del WebSocket).
// ------------------------------------------------------------
// Tramas por ciclo de 200 ms como máximo: 8 x 523 B = ~21 KB/s, muy por encima
// del caudal BLE del histórico, y sin desplazar la telemetría en vivo.
#define SYNC_WS_MAX_PER_CYCLE 8

static uint32_t s_syncRateT0 = 0;
static uint32_t s_syncRateFrames0 = 0;
static uint32_t s_syncBps = 0;

// Caudal medido hacia el navegador (B/s), promedio de ventanas de 5 s.
static uint32_t sync_rate_bps() {
    const uint32_t now = millis();
    if ((uint32_t)(now - s_syncRateT0) >= 5000) {
        const uint32_t frames = g_syncWsFrames;
        s_syncBps = (uint32_t)(((uint64_t)(frames - s_syncRateFrames0) * SD_FRAME_SIZE * 1000ULL) /
                               (uint32_t)(now - s_syncRateT0));
        s_syncRateFrames0 = frames;
        s_syncRateT0 = now;
    }
    return s_syncBps;
}

// Clientes WebSocket por slot (ws_fanout.h). Los eventos llegan por la tarea de AsyncTCP y el plan lo hace
// Task_WS_Broadcaster: sección crítica corta (solo copia y aritmética).
static WsFanout     s_fan;
static portMUX_TYPE s_fanMux = portMUX_INITIALIZER_UNLOCKED;

// Tramas del histórico solo a los clientes que pueden recibirlas (los mismos a los que se acaba de mandar la
// telemetría). Un cliente atascado no frena a los demás; lo que se pierde, el navegador lo vuelve a pedir.
static void forward_sd_frames(AsyncWebSocketClient* const* ready, int nReady) {
    static SdFrameMsg m;                      // static: 524 B
    static uint8_t buf[SYNC_WS_MSG_LEN];
    if (nReady == 0) return;
    for (int i = 0; i < SYNC_WS_MAX_PER_CYCLE; i++) {
        bool anyRoom = false;
        for (int k = 0; k < nReady; k++) anyRoom |= !ready[k]->queueIsFull();
        if (!anyRoom) return;                          // en el próximo ciclo
        if (xQueueReceive(g_sdFrameQueue, &m, 0) != pdTRUE) return;
        buf[0] = SYNC_WS_MAGIC;
        buf[1] = SYNC_WS_VERSION;
        sd_wr32(&buf[2], m.session);
        buf[6] = m.file;
        sd_wr32(&buf[7], m.frame);
        sd_wr32(&buf[11], m.rank);
        memcpy(&buf[SYNC_WS_HDR_LEN], m.data, SD_FRAME_SIZE);
        for (int k = 0; k < nReady; k++) {
            if (!ready[k]->queueIsFull()) ready[k]->binary(buf, sizeof(buf));
        }
        g_syncWsFrames++;
    }
}

// Marcas #SES,start/stop por serial (session_mark.h): las usa log_serial.py para guardar solo el monitoreo.
// Se evalúa en cada ciclo aunque no haya navegador conectado.
static void session_mark_tick() {
    static SessionMark sm;
    bool known = false, isOn = false;
    uint32_t id = 0;
    if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(20)) != pdTRUE) return;   // se ve en el ciclo siguiente
    known = g_telemetry.connected && g_telemetry.flags_known;
    isOn  = (g_telemetry.status_flags & SF_SESSION) != 0;
    id    = g_telemetry.sd_known ? g_telemetry.sd_session : 0;
    xSemaphoreGive(g_telemetryMutex);

    SessionMark::Ev ev[2];
    uint32_t stopId = 0;
    const int n = sm.update(known, isOn, id, ev, &stopId);
    for (int i = 0; i < n; i++) {
        if (ev[i] == SessionMark::STOP)            Serial.printf("#SES,stop,%lu\n", (unsigned long)stopId);
        else if (ev[i] == SessionMark::START)      Serial.printf("#SES,start,%lu\n", (unsigned long)id);
        else if (ev[i] == SessionMark::START_LATE) Serial.printf("#SES,start,%lu,late\n", (unsigned long)id);
    }
}

// ------------------------------------------------------------
//  Task_WS_Broadcaster (Núcleo 1, prioridad media).
// ------------------------------------------------------------
static void wsBroadcastTask(void* /*param*/) {
    static EcgBatch batch;   // static: es demasiado grande para el stack de la tarea
    TickType_t lastWake = xTaskGetTickCount();

    for (;;) {
        // Periodo fijo (no "trabajo + espera"): evita la deriva respecto a la
        // llegada de paquetes BLE.
        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(WS_BROADCAST_PERIOD_MS));

        // Modo prueba: llegadas de Fast_Telemetry por serial (nada si el modo está apagado).
        test_ble_flush_serial();
        session_mark_tick();

        // Sin clientes no hay a quién enviar: se descarta el ECG pendiente (al
        // conectarse un cliente no debe ver señal vieja) y no se serializa. Las
        // tramas del histórico también se descartan (y SyncCtl deja de pedir):
        // el navegador vuelve a pedir desde lo que tenga al reconectarse.
        g_wsClients = s_ws.count();
        if (s_ws.count() == 0) {
            ecg_queue_flush();
            xQueueReset(g_sdFrameQueue);
            continue;
        }

        // Plan por cliente (ws_fanout.h): un cliente con la cola llena NO detiene a los demás. Si TODOS
        // están llenos (red lenta compartida) se salta el ciclo SIN vaciar el ECG: la cola de ECG
        // acumula hasta ECG_QUEUE_LEN paquetes y se entrega lo pendiente cuando se recuperan.
        uint32_t ids[WS_FANOUT_SLOTS];
        bool present[WS_FANOUT_SLOTS], full[WS_FANOUT_SLOTS];
        WsFanout::Act act[WS_FANOUT_SLOTS];
        AsyncWebSocketClient* cl[WS_FANOUT_SLOTS];
        portENTER_CRITICAL(&s_fanMux);
        memcpy(ids, s_fan.id, sizeof(ids));
        portEXIT_CRITICAL(&s_fanMux);
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            cl[i] = ids[i] ? s_ws.client(ids[i]) : nullptr;   // nullptr si ya no está conectado
            present[i] = (cl[i] != nullptr);
            full[i] = present[i] && cl[i]->queueIsFull();
        }
        portENTER_CRITICAL(&s_fanMux);
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            if (s_fan.id[i] != ids[i]) present[i] = false;   // el slot cambió entre medio: este ciclo no se usa
        }
        const bool allFull = s_fan.plan(present, full, act);
        portEXIT_CRITICAL(&s_fanMux);
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            if (act[i] == WsFanout::CLOSE) {
                Serial.printf("[WS] Cliente #%lu no lee hace %d s (pestaña congelada o socket muerto): se cierra\n",
                              (unsigned long)ids[i], WS_STALL_CYCLES * WS_BROADCAST_PERIOD_MS / 1000);
                cl[i]->close();
            }
        }
        if (allFull) continue;

        Telemetry localCopy;
        if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        localCopy = g_telemetry;   // copia; el mutex se libera de inmediato
        xSemaphoreGive(g_telemetryMutex);

        SyncStatus sync;
        if (xSemaphoreTake(g_syncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            sync.target  = g_sync.target;
            sync.session = g_sync.t_session;
            sync.file    = g_sync.t_file;
            sync.next    = g_sync.next;
            sync.pnext   = g_sync.pnext;
            sync.active  = g_sync.inflight;
            xSemaphoreGive(g_syncMutex);
        }
        sync.bps = sync_rate_bps();

        // Serialización y envío de red SIN el mutex tomado.
        ecg_batch_drain(batch);
        String json = telemetry_to_json(localCopy, batch, millis(), &sync, test_ble_active());
        String jsonGap;   // mismo mensaje con "ecg_gap":true, solo si algún cliente perdió lotes
        AsyncWebSocketClient* ready[WS_FANOUT_SLOTS];
        int nReady = 0;
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            if (act[i] == WsFanout::SEND) {
                cl[i]->text(json.c_str(), json.length());
                ready[nReady++] = cl[i];
            } else if (act[i] == WsFanout::SEND_GAP) {
                if (jsonGap.length() == 0) {
                    jsonGap = json;
                    jsonGap.replace("\"ecg_gap\":false", "\"ecg_gap\":true");
                }
                cl[i]->text(jsonGap.c_str(), jsonGap.length());
                ready[nReady++] = cl[i];
            }
        }

        // Histórico: tramas de la SD como mensajes binarios, con lo que sobre de la
        // cola de salida (después de la telemetría en vivo, nunca en su lugar).
        forward_sd_frames(ready, nReady);
    }
}

// ------------------------------------------------------------
//  Eventos del WebSocket (logging y el ping del modo prueba, test_mode.h; los comandos del cuidador llegan
//  por rutas HTTP POST, no por el socket).
//
//  Al conectar un cliente nuevo se poda la lista si hay más de los
//  esperados: al recargar la página varias veces, el navegador puede abrir
//  un socket nuevo antes de que el ESP32 detecte que el anterior murió, y
//  esos clientes "fantasma" quedaban acumulados consumiendo RAM.
//  cleanupClients() cierra el más antiguo si hay más de WS_MAX_CLIENTS.
// ------------------------------------------------------------
#define WS_MAX_CLIENTS 3   // p. ej. el computador del cuidador, un teléfono y una pestaña recargada

static void onWsEvent(AsyncWebSocket* wsServer, AsyncWebSocketClient* client,
                       AwsEventType type, void* arg, uint8_t* data, size_t len) {
    switch (type) {
        case WS_EVT_DATA: {
            // Modo prueba (test_mode.h): ping "p,<id>" del dashboard abierto con ?test=1. Se responde de inmediato
            // con la hora del Nodo (sincronización tipo NTP del navegador) y el modo queda encendido 10 s.
            // Cualquier otro mensaje se ignora, como siempre.
            const int64_t tNow = esp_timer_get_time();
            const AwsFrameInfo* info = static_cast<const AwsFrameInfo*>(arg);
            uint32_t id = 0;
            if (info != nullptr && info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT &&
                test_parse_ping(data, len, &id)) {
                g_testMode.on_ping(millis());
                char out[40];
                snprintf(out, sizeof(out), "P,%lu,%lld", (unsigned long)id, (long long)tNow);
                client->text(out);
            }
            break;
        }
        case WS_EVT_CONNECT:
            Serial.printf("[WS] Cliente conectado #%u (total=%u)\n",
                          client->id(), wsServer->count());
            portENTER_CRITICAL(&s_fanMux);
            s_fan.add(client->id());
            portEXIT_CRITICAL(&s_fanMux);
            wsServer->cleanupClients(WS_MAX_CLIENTS);
            break;
        case WS_EVT_DISCONNECT:
            Serial.printf("[WS] Cliente desconectado #%u\n", client->id());
            portENTER_CRITICAL(&s_fanMux);
            s_fan.remove(client->id());
            portEXIT_CRITICAL(&s_fanMux);
            break;
        default:
            break;
    }
}

// ------------------------------------------------------------
//  Utilidades de las rutas HTTP.
//
//  Los handlers async_tcp corren todos en una única tarea, por eso el estado
//  del bloqueo de PIN y el cuerpo de cada petición no necesitan mutex.
// ------------------------------------------------------------
static void reply_ok(AsyncWebServerRequest* request, const char* json = "{\"status\":\"ok\"}") {
    request->send(200, "application/json", json);
}

static void reply_error(AsyncWebServerRequest* request, int code, const String& message) {
    String body = "{\"error\":\"";
    body += message;
    body += "\"}";
    request->send(code, "application/json", body);
}

// Encola una escritura GATT en g_gattWriteQueue. Devuelve false si la cola
// está llena (no debería ocurrir al ritmo humano de estas interacciones).
static bool enqueue_gatt_write(GattWriteType type, const uint8_t* payload, uint8_t len) {
    if (len > GATT_WRITE_MAX_PAYLOAD) return false;

    GattWriteRequest req;
    req.type   = type;
    req.len    = len;
    req.enq_ms = millis();
    memcpy(req.payload, payload, len);

    return xQueueSend(g_gattWriteQueue, &req, pdMS_TO_TICKS(100)) == pdTRUE;
}

// true si hay enlace BLE con el Holter en este momento. Sin enlace los
// comandos se rechazan en vez de quedar en cola: ejecutarlos minutos después,
// al reconectar, sería una sorpresa para el cuidador.
static bool holter_connected() {
    bool c = false;
    if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        c = g_telemetry.connected;
        xSemaphoreGive(g_telemetryMutex);
    }
    return c;
}

// Responde 503 si no hay enlace; devuelve true si se puede seguir.
static bool require_holter(AsyncWebServerRequest* request) {
    if (holter_connected()) return true;
    reply_error(request, 503, "Holter desconectado");
    return false;
}

// Encola y responde 200 / 503 según la cola.
static void enqueue_and_reply(AsyncWebServerRequest* request, GattWriteType type,
                              const uint8_t* payload, uint8_t len) {
    if (enqueue_gatt_write(type, payload, len)) reply_ok(request);
    else reply_error(request, 503, "cola llena");
}

// Copia de lo último que se sabe del Holter, para validar antes de encolar.
struct HolterSnap {
    bool    connected  = false;
    bool    fresh      = false;   // Slow_Telemetry vigente
    bool    flagsKnown = false;
    uint8_t battery    = BATTERY_NO_DATA;
    uint8_t flags      = 0;
};

static HolterSnap holter_snapshot() {
    HolterSnap s;
    if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s.connected  = g_telemetry.connected;
        s.fresh      = g_telemetry.connected && g_telemetry.slow_valid &&
                       (uint32_t)(millis() - g_telemetry.last_slow_rx_ms) <= HEARTBEAT_TIMEOUT_MS;
        s.flagsKnown = s.fresh && g_telemetry.flags_known;
        s.battery    = g_telemetry.battery_pct;
        s.flags      = g_telemetry.status_flags;
        xSemaphoreGive(g_telemetryMutex);
    }
    return s;
}

// ------------------------------------------------------------
//  PIN del Modo Técnico, con bloqueo tras PIN_MAX_FAILS errores seguidos.
// ------------------------------------------------------------
enum class PinResult { OK, BAD, LOCKED };

static uint8_t  s_pinFails     = 0;
static bool     s_pinLocked    = false;
static uint32_t s_pinLockUntil = 0;

static PinResult check_pin(const char* pin) {
    const uint32_t now = millis();

    if (s_pinLocked) {
        if ((int32_t)(now - s_pinLockUntil) < 0) return PinResult::LOCKED;
        s_pinLocked = false;
        s_pinFails  = 0;
    }

    if (strcmp(pin, TECH_MODE_PIN) == 0) {
        s_pinFails = 0;
        return PinResult::OK;
    }

    if (++s_pinFails >= PIN_MAX_FAILS) {
        s_pinLocked    = true;
        s_pinLockUntil = now + PIN_LOCK_MS;
    }
    return PinResult::BAD;
}

// Valida el campo "pin" del cuerpo; si falla, ya respondió y devuelve false.
static bool require_pin(AsyncWebServerRequest* request, JsonDocument& doc) {
    const char* pin = doc["pin"] | "";
    switch (check_pin(pin)) {
        case PinResult::OK:
            return true;
        case PinResult::LOCKED:
            reply_error(request, 429, "Demasiados intentos; espere un momento e intente de nuevo");
            return false;
        default:
            reply_error(request, 403, "PIN incorrecto");
            return false;
    }
}

// ------------------------------------------------------------
//  Handlers. Reciben el cuerpo JSON completo (ver register_post).
// ------------------------------------------------------------

// POST /api/ack  { "code": <0..255> }
static void handle_alarm_ack(AsyncWebServerRequest* request, const char* body, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, body, len) != DeserializationError::Ok || !doc["code"].is<int>()) {
        reply_error(request, 400, "payload invalido");
        return;
    }

    int codeRaw = doc["code"].as<int>();
    if (codeRaw < 0 || codeRaw > 0xFF) {
        reply_error(request, 400, "codigo de alarma fuera de rango");
        return;
    }

    if (!require_holter(request)) return;

    uint8_t code = (uint8_t)codeRaw;
    enqueue_and_reply(request, GattWriteType::ALARM_ACK, &code, 1);
}

// POST /api/pin  { "pin": "1234" }
// Solo valida el PIN (para que el Modo Técnico no se abra con cualquier valor);
// /api/threshold lo vuelve a exigir en cada escritura.
static void handle_pin(AsyncWebServerRequest* request, const char* body, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, body, len) != DeserializationError::Ok) {
        reply_error(request, 400, "payload invalido");
        return;
    }
    if (!require_pin(request, doc)) return;
    reply_ok(request);
}

// POST /api/threshold  (Modo Técnico, protegido por PIN)
// { "pin": "1234", "alarm_code": <u8>, "value": <entero> }
// alarm_code es el código de una alarma con umbral o el de un parámetro del Modo Técnico de la
// sección de presión (TECH_*, 0x40..0x46: polaridad de la válvula, umbrales oscilométricos,
// recta mV/mmHg e intervalo de medición); todos viajan igual por Threshold_Setup.
// El PIN se compara en el propio ESP32 antes de reenviar (Sección 5). El
// código, el rango, los decimales y el orden entre umbrales también se
// validan aquí (alarm_table.cpp): el Holter repite las comprobaciones, pero
// NimBLE no entrega su código de error, así que el cuidador solo vería un
// rechazo genérico.
static void handle_threshold(AsyncWebServerRequest* request, const char* body, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, body, len) != DeserializationError::Ok) {
        reply_error(request, 400, "payload invalido");
        return;
    }

    if (!require_pin(request, doc)) return;

    if (!doc["alarm_code"].is<int>() || !doc["value"].is<float>()) {
        reply_error(request, 400, "faltan campos");
        return;
    }

    int   alarmCodeRaw = doc["alarm_code"].as<int>();
    float value        = doc["value"].as<float>();

    if (alarmCodeRaw < 0 || alarmCodeRaw > 0xFF) {
        reply_error(request, 400, "Ese código no tiene un valor configurable");
        return;
    }

    char msg[112];
    if (alarm_threshold_check((uint8_t)alarmCodeRaw, value, msg, sizeof(msg)) != ThrCheck::OK) {
        reply_error(request, 400, msg);
        return;
    }

    if (!require_holter(request)) return;

    // Payload: [0] = código de alarma que se está configurando,
    //          [1-4] = nuevo valor umbral (float LE, siempre entero).
    uint8_t payload[5];
    payload[0] = (uint8_t)alarmCodeRaw;
    memcpy(&payload[1], &value, sizeof(float));

    enqueue_and_reply(request, GattWriteType::THRESHOLD_SETUP, payload, sizeof(payload));
}

// POST /api/session
//   { "action": "stop" }
//   { "action": "start", "y":2026, "mo":10, "d":14, "h":21, "mi":5, "s":30 }
// El inicio lleva la hora LOCAL del navegador (el ESP32 no tiene hora real):
// se reenvía tal cual al Holter dentro de Session_Control (8 B), que
// energiza sus periféricos y programa su RTC con ella.
// Rechazos del propio Nodo (antes de enviar): hora inválida y Holter ocupado
// arrancando o deteniendo. La batería NO impide iniciar (ni baja ni sin lectura):
// si de verdad está agotada, el Holter entra solo en Apagado Seguro.
static void handle_session(AsyncWebServerRequest* request, const char* body, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, body, len) != DeserializationError::Ok) {
        reply_error(request, 400, "payload invalido");
        return;
    }

    const char* action = doc["action"] | "";
    const bool isStart = (strcmp(action, "start") == 0);
    const bool isStop  = (strcmp(action, "stop") == 0);
    if (!isStart && !isStop) {
        reply_error(request, 400, "accion invalida");
        return;
    }

    uint8_t payload[SESSION_START_LEN];
    uint8_t payloadLen;

    if (isStart) {
        if (!doc["y"].is<int>()  || !doc["mo"].is<int>() || !doc["d"].is<int>() ||
            !doc["h"].is<int>()  || !doc["mi"].is<int>() || !doc["s"].is<int>()) {
            reply_error(request, 400, "Hora inválida");
            return;
        }
        const int y  = doc["y"].as<int>();
        const int mo = doc["mo"].as<int>();
        const int d  = doc["d"].as<int>();
        const int h  = doc["h"].as<int>();
        const int mi = doc["mi"].as<int>();
        const int s  = doc["s"].as<int>();
        if (!calendar_time_valid(y, mo, d, h, mi, s)) {
            reply_error(request, 400, "Hora inválida");
            return;
        }
        payload[0] = 0x01;
        payload[1] = (uint8_t)(y & 0xFF);
        payload[2] = (uint8_t)(y >> 8);
        payload[3] = (uint8_t)mo;
        payload[4] = (uint8_t)d;
        payload[5] = (uint8_t)h;
        payload[6] = (uint8_t)mi;
        payload[7] = (uint8_t)s;
        payloadLen = SESSION_START_LEN;
    } else {
        payload[0] = 0x00;
        payloadLen = SESSION_STOP_LEN;
    }

#if REQUIRE_PIN_FOR_STOP
    if (isStop && !require_pin(request, doc)) return;   // 403 PIN incorrecto / 429 bloqueado
#endif

    if (!require_holter(request)) return;

    const HolterSnap snap = holter_snapshot();

    // Ocupado: hay otro comando de sesión pendiente o se ejecutó hace un instante.
    // Durante la estabilización del ECG (SF_SETTLING) solo se rechaza INICIAR: el Holter ya
    // terminó su secuencia de inicio (su "ocupado" se libera antes de la estabilización) y
    // acepta Detener, que no debe esperar en una emergencia.
    const bool settling = snap.flagsKnown && (snap.flags & SF_SETTLING);
    if ((settling && isStart) || session_cmd_busy(millis())) {
        reply_error(request, 409, "El Holter está ocupado");
        return;
    }

    if (!enqueue_gatt_write(GattWriteType::SESSION_CONTROL, payload, payloadLen)) {
        reply_error(request, 503, "cola llena");
        return;
    }
    session_cmd_mark_enqueued();
    reply_ok(request);
}

// POST /api/sd_erase  { "pin": "1234" }   (Modo Técnico)
// Borra los registros (.BIN) de la microSD del Holter para dejarla libre antes de
// monitorear. Solo en Reposo: con monitoreo en curso se rechaza aquí (409) y el
// Holter lo repite. El resultado final llega por el WebSocket en "sd_erase".
static void handle_sd_erase(AsyncWebServerRequest* request, const char* body, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, body, len) != DeserializationError::Ok) {
        reply_error(request, 400, "payload invalido");
        return;
    }
    if (!require_pin(request, doc)) return;   // 403 PIN incorrecto / 429 bloqueado
    if (!require_holter(request)) return;

    const HolterSnap snap = holter_snapshot();
    if (!snap.flagsKnown) {
        reply_error(request, 409, "No se conoce el estado del Holter: espere su telemetría");
        return;
    }
    if (snap.flags & (SF_SESSION | SF_SETTLING)) {
        reply_error(request, 409, "Detenga el monitoreo antes de borrar la tarjeta");
        return;
    }
    if (session_cmd_busy(millis())) {
        reply_error(request, 409, "El Holter está ocupado");
        return;
    }
    const uint8_t payload[SESSION_ERASE_LEN] = { 0x02 };
    if (!enqueue_gatt_write(GattWriteType::SESSION_CONTROL, payload, SESSION_ERASE_LEN)) {
        reply_error(request, 503, "cola llena");
        return;
    }
    session_cmd_mark_enqueued();
    reply_ok(request);
}

// POST /api/sync  { "session": <u32>, "file": <u8>, "from": <u32>, "prio": <u32> }
// El navegador dice desde qué trama (en orden) y desde qué rango prioritario le
// falta el histórico del archivo (session, file) que el Holter está grabando;
// session 0 = dejar de pedir. "prio" es opcional (0 si falta). El Nodo pide al
// Holter de a SYNC_BATCH_FRAMES y reenvía las tramas por el WebSocket. Sin PIN: es
// solo lectura. Responde 200 aunque el Holter no esté o grabe otro archivo (en ese
// caso no se envía nada y el JSON lo muestra en "sync").
static void handle_sync(AsyncWebServerRequest* request, const char* body, size_t len) {
    JsonDocument doc;
    if (deserializeJson(doc, body, len) != DeserializationError::Ok ||
        !doc["session"].is<uint32_t>() || !doc["file"].is<int>() || !doc["from"].is<uint32_t>()) {
        reply_error(request, 400, "payload invalido");
        return;
    }
    const int file = doc["file"].as<int>();
    if (file < 0 || file > 0xFF) {
        reply_error(request, 400, "archivo fuera de rango");
        return;
    }
    if (xSemaphoreTake(g_syncMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        reply_error(request, 503, "ocupado");
        return;
    }
    g_sync.set_target(doc["session"].as<uint32_t>(), (uint8_t)file, doc["from"].as<uint32_t>(),
                      doc["prio"].is<uint32_t>() ? doc["prio"].as<uint32_t>() : 0);
    xSemaphoreGive(g_syncMutex);
    xQueueReset(g_sdFrameQueue);   // lo que quedaba en cola era del pedido anterior
    reply_ok(request);
}

// GET /api/alarms
// Tabla única de alarmas (alarm_table.cpp): el dashboard toma de aquí los
// nombres, y para las que tienen umbral, la unidad, el rango entero y el
// valor por defecto, y "cur": el último umbral que el Nodo le envió con éxito (el Holter no
// permite leer el suyo, así que puede estar desactualizado). No contiene el PIN.
// Los parámetros del Modo Técnico de la sección de presión van en la misma lista con
// "param": true (no son alarmas), "help" y, si corresponde, "divides".
static void handle_alarms_get(AsyncWebServerRequest* request) {
    JsonDocument doc;
    JsonArray arr = doc["alarms"].to<JsonArray>();
    for (size_t i = 0; i < ALARM_TABLE_SIZE; i++) {
        const AlarmInfo& a = kAlarmTable[i];
        JsonObject o = arr.add<JsonObject>();
        o["code"]     = a.code;
        o["name"]     = a.name;
        o["editable"] = a.editable;
        if (a.editable) {
            o["unit"]     = a.unit;
            o["min"]      = a.min;
            o["max"]      = a.max;
            o["def"]      = a.def;
            o["cur"]      = alarm_threshold_known(a.code);   // último valor que el Nodo envió (o el default)
            o["decimals"] = false;
            if (a.param)       o["param"]   = true;
            if (a.help)        o["help"]    = a.help;
            if (a.divides > 0) o["divides"] = a.divides;
        }
    }
    String out;
    out.reserve(measureJson(doc));
    serializeJson(doc, out);
    request->send(200, "application/json", out);
}

// GET /api/config  ->  { "pin_for_stop": bool }
static void handle_config_get(AsyncWebServerRequest* request) {
    request->send(200, "application/json",
                  REQUIRE_PIN_FOR_STOP ? "{\"pin_for_stop\":true}" : "{\"pin_for_stop\":false}");
}

// ------------------------------------------------------------
//  Registro de un POST con cuerpo JSON.
//
//  El cuerpo puede llegar en varios fragmentos TCP: se acumula en
//  request->_tempObject (la librería lo libera al destruir la petición) y el
//  handler se llama UNA vez, desde onRequest, cuando el cuerpo está completo.
// ------------------------------------------------------------
typedef void (*PostHandler)(AsyncWebServerRequest* request, const char* body, size_t len);

static void on_body_chunk(AsyncWebServerRequest* request, uint8_t* data, size_t len,
                          size_t index, size_t total) {
    if (total == 0 || total > POST_BODY_MAX || index + len > total) return;   // lo resuelve on_request_done
    if (index == 0) {
        request->_tempObject = malloc(total);
    }
    if (request->_tempObject != nullptr) {
        memcpy((uint8_t*)request->_tempObject + index, data, len);
    }
}

static void on_request_done(AsyncWebServerRequest* request, PostHandler handler) {
    const size_t total = request->contentLength();
    if (total > POST_BODY_MAX) {
        reply_error(request, 413, "cuerpo demasiado grande");
        return;
    }
    if (total == 0 || request->_tempObject == nullptr) {
        reply_error(request, 400, "payload invalido");
        return;
    }
    handler(request, (const char*)request->_tempObject, total);
}

static void register_post(const char* path, PostHandler handler) {
    s_server.on(path, HTTP_POST,
        [handler](AsyncWebServerRequest* request) { on_request_done(request, handler); },
        nullptr,
        on_body_chunk);
}

// ------------------------------------------------------------
//  Registro de rutas HTTP + WebSocket + archivos estáticos.
// ------------------------------------------------------------
static void setup_routes() {
    s_server.addHandler(&s_ws);
    s_ws.onEvent(onWsEvent);

    // Archivos estáticos desde LittleFS: todo data/ (index.html, style.css, app.js, holter_db.js,
    // record.js y test_mode.js).
    // En LittleFS están comprimidos (index.html.gz, app.js.gz...; tools/gzip_data.py): la librería
    // entrega el .gz con Content-Encoding: gzip. "no-cache" + ETag: al recargar, el navegador solo
    // pregunta si cambió cada archivo y el Nodo responde 304 sin reenviarlo; tras un uploadfs baja
    // la versión nueva sin tener que forzar la recarga.
    s_server.serveStatic("/", LittleFS, "/")
        .setDefaultFile("index.html")
        .setCacheControl("no-cache");

    register_post("/api/ack",       handle_alarm_ack);
    register_post("/api/pin",       handle_pin);
    register_post("/api/threshold", handle_threshold);
    register_post("/api/session",   handle_session);
    register_post("/api/sd_erase",  handle_sd_erase);
    register_post("/api/sync",      handle_sync);

    s_server.on("/api/alarms", HTTP_GET, handle_alarms_get);
    s_server.on("/api/config", HTTP_GET, handle_config_get);

    s_server.onNotFound([](AsyncWebServerRequest* request) {
        request->send(404, "text/plain", "No encontrado");
    });
}

void web_server_start() {
    if (!LittleFS.begin(true)) {
        Serial.println("[WebServer] ERROR: no se pudo montar LittleFS");
    }

    // Access Point local: cualquier dispositivo con navegador se conecta
    // a esta red y accede por http://192.168.4.1 (Sección 5).
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASSWORD, AP_CHANNEL);

    // Potencia TX del AP (config.h, WIFI_AP_TX_POWER).
    WiFi.setTxPower(WIFI_AP_TX_POWER);

    // Canal de 20 MHz (no 40): ocupa la mitad de la banda de 2.4 GHz y deja más espacio al
    // salto de frecuencias del BLE. El dashboard no necesita el caudal de HT40.
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);

    Serial.print("[WebServer] AP iniciado, IP: ");
    Serial.println(WiFi.softAPIP());

    setup_routes();
    s_server.begin();

    xTaskCreatePinnedToCore(
        wsBroadcastTask,
        "WS_Broadcast",
        5120,
        nullptr,
        2,      // prioridad media
        nullptr,
        1       // Núcleo 1
    );
}
