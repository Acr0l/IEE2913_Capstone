#include "puente_ble.h"
#include "banco_estado.h"

#include <NimBLEDevice.h>

#if __has_include("esp_coexist.h")
#include "esp_coexist.h"
#define HAVE_ESP_COEXIST 1
#endif

// ============================================================
//  Task_Banco_BLE (Núcleo 0). Versión reducida de ble_client.cpp de producción: mismos parámetros de conexión
//  y de coexistencia WiFi/BLE, sin MAC guardada (siempre escanea: en el banco se cambian placas seguido) y sin
//  decodificar nada.
// ============================================================

#define SCAN_TIME_SEC           5
#define SCAN_INTERVAL_MS        100
#define SCAN_WINDOW_MS          30
#define CONNECT_TIMEOUT_SEC     5
#define MTU_WAIT_MS             3000
#define LOOP_WAIT_MS            50
#define PREFERRED_MTU           247

// Iguales a BLE_CONN_* de MCU/app_config.h (30-50 ms, latencia 0, supervision timeout 4 s).
#define CONN_INTERVAL_MIN       24
#define CONN_INTERVAL_MAX       40
#define CONN_LATENCY            0
#define CONN_SUP_TIMEOUT        400

static const uint32_t kBackoffMs[] = { 1000, 3000, 5000 };

static NimBLEClient*               s_client = nullptr;
static NimBLERemoteCharacteristic* s_cmd    = nullptr;

static void set_coex(bool linkUp) {
#ifdef HAVE_ESP_COEXIST
    static int s_mode = -1;
    if (s_mode == (int)linkUp) return;
    s_mode = (int)linkUp;
    // Sin enlace: equilibrada (el dashboard debe cargar aunque no haya Holter). Con enlace también: en el banco
    // el caudal es bajo y el dashboard es la herramienta.
    esp_coex_preference_set(ESP_COEX_PREFER_BALANCE);
#else
    (void)linkUp;
#endif
}

// ---- Notificaciones (tarea host de NimBLE): se reenvían tal cual ----
static void onResp(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool)   { banco_to_ws(BANCO_CH_RESP, d, n); }
static void onStatus(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) { banco_to_ws(BANCO_CH_STATUS, d, n); }
static void onStream(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) { banco_to_ws(BANCO_CH_STREAM, d, n); }
static void onLog(NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool)    { banco_to_ws(BANCO_CH_LOG, d, n); }

static bool subscribe(NimBLERemoteService* svc, const char* uuid, notify_callback cb) {
    NimBLERemoteCharacteristic* chr = svc->getCharacteristic(uuid);
    if (chr == nullptr || !chr->canNotify() || !chr->subscribe(true, cb, /*response=*/true)) {
        Serial.printf("[banco BLE] No se pudo suscribir a %s\n", uuid);
        return false;
    }
    return true;
}

static void set_link(bool up, uint16_t mtu, const char* mac) {
    portENTER_CRITICAL(&g_linkMux);
    g_link.connected = up;
    g_link.mtu = mtu;
    if (!up) g_link.rssiValid = false;
    strncpy(g_link.mac, mac != nullptr ? mac : "", sizeof(g_link.mac) - 1);
    g_link.mac[sizeof(g_link.mac) - 1] = '\0';
    portEXIT_CRITICAL(&g_linkMux);
}

// Conecta, espera el MTU y se suscribe. true con el enlace listo.
static bool establish(const NimBLEAddress& addr) {
    if (s_client == nullptr) {
        s_client = NimBLEDevice::createClient();
        s_client->setConnectionParams(CONN_INTERVAL_MIN, CONN_INTERVAL_MAX, CONN_LATENCY, CONN_SUP_TIMEOUT);
        s_client->setConnectTimeout(CONNECT_TIMEOUT_SEC);
    }
    if (!s_client->connect(addr)) return false;

    const uint32_t t0 = millis();
    while (s_client->isConnected() && s_client->getMTU() < BANCO_MIN_ATT_MTU && millis() - t0 < MTU_WAIT_MS) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!s_client->isConnected()) return false;
    if (s_client->getMTU() < BANCO_MIN_ATT_MTU) {
        Serial.printf("[banco BLE] MTU %u < %u: se descarta la conexión\n", s_client->getMTU(), BANCO_MIN_ATT_MTU);
        s_client->disconnect();
        return false;
    }

    NimBLERemoteService* svc = s_client->getService(BANCO_SERVICE_UUID);
    if (svc == nullptr) {
        Serial.println("[banco BLE] El dispositivo no tiene el servicio del banco");
        s_client->disconnect();
        return false;
    }
    s_cmd = svc->getCharacteristic(BANCO_CMD_UUID);
    // RESP, STATUS y LOG son indispensables; STREAM llega en las fases de ECG y presión.
    if (s_cmd == nullptr || !subscribe(svc, BANCO_RESP_UUID, onResp) || !subscribe(svc, BANCO_STATUS_UUID, onStatus) ||
        !subscribe(svc, BANCO_LOG_UUID, onLog)) {
        s_cmd = nullptr;
        s_client->disconnect();
        return false;
    }
    (void)subscribe(svc, BANCO_STREAM_UUID, onStream);
    return true;
}

static bool scan_and_connect() {
    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setActiveScan(true);
    scan->setInterval(SCAN_INTERVAL_MS);
    scan->setWindow(SCAN_WINDOW_MS);
    scan->start(SCAN_TIME_SEC, false);
    NimBLEScanResults results = scan->getResults();

    bool ok = false;
    for (int i = 0; i < results.getCount() && !ok; i++) {
        NimBLEAdvertisedDevice dev = results.getDevice(i);
        const bool byName = dev.haveName() && dev.getName().find(BANCO_DEVICE_NAME) != std::string::npos;
        const bool bySvc  = dev.isAdvertisingService(NimBLEUUID(BANCO_SERVICE_UUID));
        if (!byName && !bySvc) continue;

        Serial.printf("[banco BLE] Holter de banco encontrado: %s\n", dev.getAddress().toString().c_str());
        if (establish(dev.getAddress())) {
            set_link(true, s_client->getMTU(), dev.getAddress().toString().c_str());
            ok = true;
        }
    }
    scan->clearResults();
    return ok;
}

// Una orden que no llegó al Holter se responde aquí (rc BANCO_RC_NODO) para que el navegador no espere.
static void fail_cmd(const WsToBle& cmd) {
    if (cmd.noResp || cmd.len < 2 || cmd.data[0] == 0) return;   // keepalive o sin respuesta esperada
    uint8_t r[5];
    banco_to_ws(BANCO_CH_RESP, r, banco_nodo_fail_resp(cmd, r));
}

static void drain_commands_failed() {
    WsToBle cmd;
    while (xQueueReceive(g_toBle, &cmd, 0) == pdTRUE) fail_cmd(cmd);
}

static void bleTask(void*) {
    NimBLEDevice::init("");
    NimBLEDevice::setMTU(PREFERRED_MTU);
    set_coex(false);
#ifdef ESP_PLATFORM
    NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_DEFAULT);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_SCAN);
#endif

    uint8_t  backoff = 0;
    bool     wasUp = false;
    uint32_t lastRssi = 0;

    for (;;) {
        const bool up = (s_client != nullptr) && s_client->isConnected() && s_cmd != nullptr;

        if (wasUp && !up) {
            wasUp = false;
            s_cmd = nullptr;
            portENTER_CRITICAL(&g_linkMux);
            g_link.drops++;
            portEXIT_CRITICAL(&g_linkMux);
            set_link(false, 0, nullptr);
            Serial.println("[banco BLE] Enlace con el Holter perdido");
        }

        if (!up) {
            drain_commands_failed();
            set_coex(false);
            if (!scan_and_connect()) {
                const uint32_t w = kBackoffMs[backoff];
                if (backoff < (sizeof(kBackoffMs) / sizeof(kBackoffMs[0])) - 1) backoff++;
                vTaskDelay(pdMS_TO_TICKS(w));
                continue;
            }
            backoff = 0;
            wasUp = true;
            lastRssi = 0;
            set_coex(true);
            Serial.println("[banco BLE] Conectado y suscrito al Holter de banco");
        }

        if (millis() - lastRssi >= BANCO_RSSI_PERIOD_MS) {
            lastRssi = millis();
            const int rssi = s_client->getRssi();
            portENTER_CRITICAL(&g_linkMux);
            g_link.rssiValid = (rssi < 0 && rssi > -128);
            g_link.rssi = (int8_t)rssi;
            g_link.mtu = s_client->getMTU();
            portEXIT_CRITICAL(&g_linkMux);
        }

        WsToBle cmd;
        if (xQueueReceive(g_toBle, &cmd, pdMS_TO_TICKS(LOOP_WAIT_MS)) == pdTRUE) {
            if (s_cmd == nullptr || !s_cmd->writeValue(cmd.data, cmd.len, /*response=*/!cmd.noResp)) {
                if (!cmd.noResp) Serial.printf("[banco BLE] La orden op 0x%02x no llegó al Holter\n", cmd.data[1]);
                fail_cmd(cmd);
            }
        }
    }
}

void puente_ble_start() {
    xTaskCreatePinnedToCore(bleTask, "Banco_BLE", 8192, nullptr, 3, nullptr, 0);
}
