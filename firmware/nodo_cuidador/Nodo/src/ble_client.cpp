#include "ble_client.h"
#include "ble_commands.h"
#include "config.h"
#include "alarm_table.h"
#include "shared_state.h"
#include "test_ble.h"

#include <NimBLEDevice.h>
#include <Preferences.h>

// Arbitraje de coexistencia WiFi/BT del ESP32 (un solo radio 2.4 GHz compartido).
#if __has_include("esp_coexist.h")
#include "esp_coexist.h"
#include "esp_timer.h"
#define HAVE_ESP_COEXIST 1
#else
#warning "esp_coexist.h no disponible: la coexistencia WiFi/BT queda sin ajustar"
#endif

// ============================================================
//  Task_BLE_Client (Núcleo 0, prioridad alta)
//
//  Cliente GATT hacia el Holter. Responsabilidades (Sección 4
//  del documento de arquitectura):
//    1) Escaneo/conexión, con MAC persistida en NVS.
//    2) Suscripción (notify) a Slow_Telemetry, Fast_Telemetry, Alarms y, si el
//       Holter lo ofrece, SD_Sync_Data (histórico de la SD, src/sd_sync.h).
//    3) Deserialización Little-Endian byte a byte (nunca cast
//       directo de buffer a struct, por padding).
//    4) Escritura del estado compartido (Telemetry bajo mutex; ECG por cola).
//    5) Reconexión con espera creciente (2 s, 5 s, 10 s) entre intentos.
//    6) Consumo de g_gattWriteQueue y ejecución de los comandos
//       (ble_commands.cpp), informando el resultado real de cada uno.
//    7) Robustez frente a la coexistencia WiFi/BLE (el AP WiFi del Nodo y
//       este cliente BLE comparten el único radio del ESP32): reparto del
//       árbitro de coexistencia (COEX_PREFER_BLE_WITH_LINK), parámetros de conexión explícitos
//       (intervalo 30-50 ms, supervision timeout 4 s) y espera del MTU
//       negociado ANTES de suscribirse, para que Fast_Telemetry (102 B)
//       nunca llegue truncado.
//
//  Los callbacks de notificación (onSlowTelemetry, onFastTelemetry,
//  onAlarms) NO corren en esta tarea sino en la tarea host de NimBLE: deben
//  ser breves, por eso toman el mutex con una espera corta y el ECG va por
//  cola sin mutex.
// ============================================================

#define NVS_NAMESPACE       "holter_ble"
#define NVS_KEY_MAC          "mac"
#define NVS_KEY_MAC_TYPE     "mac_type"

// NimBLEScan::start(duration, ...) espera SEGUNDOS, no milisegundos. Pasar
// milisegundos congelaba la tarea dentro de start() durante horas.
#define SCAN_TIME_SEC         5
#define CONNECT_RETRY_STEPS   3

// NimBLEClient::setConnectTimeout() también va en segundos (por defecto 30 s,
// que dejaba la tarea bloqueada medio minuto por intento fallido).
#define BLE_CONNECT_TIMEOUT_SEC 5

// Espera entre intentos fallidos: el primero rápido (un corte breve se recupera enseguida) y después largo.
// IMPORTANTE: mientras busca al Holter el radio (único, compartido con el AP WiFi) está escaneando o iniciando
// conexión; con esperas cortas y el Holter apagado el WiFi casi no tenía radio y el dashboard no cargaba.
// Por eso, además, sin enlace la coexistencia pasa a "equilibrada" y el escaneo usa ~30 % del tiempo
// (set_coex, SCAN_*), y la conexión directa por MAC solo se intenta en el primer intento de cada búsqueda.
static const uint32_t kBackoffStepsMs[CONNECT_RETRY_STEPS] = { 1000, 5000, 10000 };

// Escaneo: ventana de 30 ms cada 100 ms (el resto del tiempo el radio queda para el WiFi).
#define SCAN_INTERVAL_MS 100
#define SCAN_WINDOW_MS    30

// Potencia de transmisión del Nodo: +9 dBm (máximo del ESP32; NimBLE-Arduino deja +3 dBm por defecto).
// El Holter transmite a +8 dBm (prj.conf). Más potencia en ambos sentidos = más alcance y menos
// reintentos; el ESP32 está alimentado por USB, el consumo no importa.
#define BLE_TX_POWER ESP_PWR_LVL_P9

// Cada cuánto se lee el RSSI de la conexión (para el dashboard: probar el alcance en terreno).
#define RSSI_PERIOD_MS 2000

// Con cola de comandos vacía, la tarea espera como máximo esto antes de
// volver a comprobar que el enlace sigue vivo.
#define BLE_LOOP_WAIT_MS 50

// ------------------------------------------------------------
//  Parámetros de conexión BLE y MTU (coexistencia WiFi/BLE).
//  DEBEN coincidir con BLE_CONN_* de MCU/app_config.h y con
//  CONFIG_BT_PERIPHERAL_PREF_* de MCU/prj.conf.
//  Unidades NimBLE/BLE: intervalo en pasos de 1.25 ms, timeout en
//  pasos de 10 ms. Validez: timeout > (1 + latencia) * interv_max * 2.
//  El ECG llega en ráfagas de 102 B a 5 Hz, así que 30-50 ms de
//  intervalo sobran de caudal y dejan margen cuando el WiFi ocupa
//  el radio varios intervalos seguidos (un supervision timeout
//  corto convertía esa ráfaga de WiFi en una desconexión).
// ------------------------------------------------------------
#define BLE_CONN_INTERVAL_MIN   24    // 30 ms
#define BLE_CONN_INTERVAL_MAX   40    // 50 ms
#define BLE_CONN_LATENCY         0
#define BLE_CONN_SUP_TIMEOUT   400    // 4 s

// MTU ATT preferido (igual a CONFIG_BT_L2CAP_TX_MTU del Holter) y mínimo
// necesario para Fast_Telemetry: payload (102 B) + 3 B de cabecera ATT. Con el MTU
// por defecto (23 B) el Holter no puede notificar 102 B: los truncaría.
#define BLE_PREFERRED_MTU       247
#define BLE_MIN_NOTIFY_MTU      (FAST_TELEMETRY_FULL_LEN + 3)
#define BLE_MTU_WAIT_MS        3000

// 1 = si el MTU no alcanza BLE_MIN_NOTIFY_MTU dentro de BLE_MTU_WAIT_MS se
// descarta la conexión y se reintenta (mejor sin enlace que con ECG truncado).
// 0 = se continúa igual, solo con aviso en el log.
#define BLE_REQUIRE_MTU          1

// Espera máxima por el mutex dentro de los callbacks de notificación (corren
// en la tarea host de NimBLE: no deben bloquearla).
#define NOTIFY_LOCK_WAIT_MS     20

static NimBLEClient* s_client = nullptr;

// Histórico de la SD: característica de pedido del Holter conectado (nullptr si
// el firmware del Holter no la tiene) y reensamblado de SD_Sync_Data.
static NimBLERemoteCharacteristic* s_syncReqChr = nullptr;
static FrameAssembler s_frameAsm;     // solo lo usa el callback (tarea host de NimBLE)
static SdFrameMsg     s_frameMsg;     // estático: 524 B, no va a la pila de NimBLE

static String  s_savedMac;                       // vacío si no hay MAC guardada en NVS
static uint8_t s_savedMacType = BLE_ADDR_PUBLIC; // tipo de dirección asociado a s_savedMac

// ------------------------------------------------------------
//  Helpers de deserialización Little-Endian (patrón de la
//  Sección 4 del documento; evita depender de packing de
//  structs entre plataformas distintas).
// ------------------------------------------------------------
static uint16_t readU16LE(const uint8_t* buf, size_t offset) {
    return (uint16_t)buf[offset] | ((uint16_t)buf[offset + 1] << 8);
}

static uint32_t readU32LE(const uint8_t* buf, size_t offset) {
    return  (uint32_t)buf[offset]
          | ((uint32_t)buf[offset + 1] << 8)
          | ((uint32_t)buf[offset + 2] << 16)
          | ((uint32_t)buf[offset + 3] << 24);
}

static float readF32LE(const uint8_t* buf, size_t offset) {
    uint32_t raw = readU32LE(buf, offset);
    float out;
    memcpy(&out, &raw, sizeof(float));
    return out;
}

// ------------------------------------------------------------
//  Coexistencia WiFi/BT: reparto del radio en el árbitro interno de
//  Espressif. Con el Holter conectado, COEX_PREFER_BLE_WITH_LINK (config.h)
//  elige entre prioridad BLE (protege el enlace frente a ráfagas del AP)
//  y equilibrado (más tiempo de radio para el dashboard). Se llama tras
//  NimBLEDevice::init(), es decir, con el controlador BT ya levantado.
//
//  Nota: esp_wifi_set_ps() no se usa a propósito: el ahorro de
//  energía WiFi aplica al modo estación, no al modo AP de este Nodo.
// ------------------------------------------------------------
// Con enlace: según COEX_PREFER_BLE_WITH_LINK. Sin enlace (buscando al Holter): equilibrada, para que el
// AP WiFi y el dashboard sigan respondiendo aunque el Holter esté apagado o lejos.
static void set_coex(bool linkUp) {
#ifdef HAVE_ESP_COEXIST
    static int s_mode = -1;
    if (s_mode == (int)linkUp) return;
    s_mode = (int)linkUp;
    const bool preferBt = linkUp && COEX_PREFER_BLE_WITH_LINK;
    esp_err_t err = esp_coex_preference_set(preferBt ? ESP_COEX_PREFER_BT : ESP_COEX_PREFER_BALANCE);
    Serial.printf("[BLE] Coexistencia WiFi/BT: %s (%s)\n", preferBt ? "prioridad BT" : "equilibrada",
                  err == ESP_OK ? "ok" : esp_err_to_name(err));
#else
    (void)linkUp;
#endif
}

// Crea el cliente una sola vez y le fija los parámetros de conexión
// explícitos (se aplican en cada connect()).
static NimBLEClient* ensure_client() {
    if (s_client == nullptr) {
        s_client = NimBLEDevice::createClient();
        s_client->setConnectionParams(BLE_CONN_INTERVAL_MIN, BLE_CONN_INTERVAL_MAX,
                                      BLE_CONN_LATENCY, BLE_CONN_SUP_TIMEOUT);
        s_client->setConnectTimeout(BLE_CONNECT_TIMEOUT_SEC);
    }
    return s_client;
}

// Espera a que el ATT_MTU negociado permita Fast_Telemetry completa. Se
// llama ANTES de suscribirse: el Holter solo notifica tras escribirse el
// CCC, así que nada llega (ni se trunca) mientras el MTU no está listo.
// Devuelve true si el enlace queda listo para suscribir.
static bool prepare_link(NimBLEClient* client) {
    const uint32_t t0 = millis();
    uint16_t mtu = 0;

    while (client->isConnected()) {
        mtu = client->getMTU();
        if (mtu >= BLE_MIN_NOTIFY_MTU) {
            Serial.printf("[BLE] MTU negociado: %u\n", (unsigned)mtu);
            return true;
        }
        if ((uint32_t)(millis() - t0) >= BLE_MTU_WAIT_MS) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (!client->isConnected()) {
        Serial.println("[BLE] Enlace perdido mientras se esperaba el MTU");
        return false;
    }

#if BLE_REQUIRE_MTU
    Serial.printf("[BLE] ERROR: MTU=%u < %u tras %d ms; se descarta la conexion\n",
                  (unsigned)mtu, (unsigned)BLE_MIN_NOTIFY_MTU, BLE_MTU_WAIT_MS);
    client->disconnect();
    return false;
#else
    Serial.printf("[BLE] WARN: MTU=%u < %u; Fast_Telemetry podria llegar truncada\n",
                  (unsigned)mtu, (unsigned)BLE_MIN_NOTIFY_MTU);
    return true;
#endif
}

// ------------------------------------------------------------
//  Persistencia de la MAC del Holter en NVS (Preferences.h).
//
//  Se guarda también el tipo de dirección (público/random) junto
//  a la MAC. NimBLEAddress(mac) sin tipo explícito asume
//  BLE_ADDR_PUBLIC; si el Holter anunciara con dirección random,
//  connect_by_mac() fallaría en cada boot posterior al primero (con
//  fallback silencioso a escaneo). Guardar el tipo real permite la
//  reconexión rápida por MAC sin depender de un escaneo completo.
// ------------------------------------------------------------
static String load_saved_mac() {
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, /*readOnly=*/true);
    String mac = prefs.getString(NVS_KEY_MAC, "");
    s_savedMacType = prefs.getUChar(NVS_KEY_MAC_TYPE, BLE_ADDR_PUBLIC);
    prefs.end();
    return mac;
}

static void save_mac(const String& mac, uint8_t addrType) {
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, /*readOnly=*/false);
    prefs.putString(NVS_KEY_MAC, mac);
    prefs.putUChar(NVS_KEY_MAC_TYPE, addrType);
    prefs.end();
}

// ------------------------------------------------------------
//  Callbacks de notificación GATT (tarea host de NimBLE). Cada
//  característica tiene el suyo, así que no hay que identificarla por UUID.
// ------------------------------------------------------------
static void onSlowTelemetry(NimBLERemoteCharacteristic* /*chr*/, uint8_t* data, size_t length, bool /*isNotify*/) {
    if (length < SLOW_TELEMETRY_MIN_LEN) {
        Serial.printf("[BLE] Slow_Telemetry: paquete corto (%u bytes)\n", (unsigned)length);
        return;
    }

    // Se decodifica fuera del mutex; la sección crítica solo copia.
    const uint8_t  battery   = data[0];
    const uint16_t hr        = readU16LE(data, 1);   // 0 = FC NO VÁLIDA, NO "0 lpm"
    const uint8_t  electrode = data[3];
    const uint8_t  pump      = data[4];
    const uint8_t  valve     = data[5];
    const uint8_t  fault     = data[6];
    const float    sbp       = readF32LE(data, 7);
    const float    dbp       = readF32LE(data, 11);
    const float    map       = readF32LE(data, 15);

    // Con 19 B (Holter sin flags) el estado de sesión se desconoce: el
    // dashboard no asume reposo ni monitoreo.
    const bool    flagsKnown = (length >= SLOW_TELEMETRY_FLAGS_LEN);
    const uint8_t flags      = flagsKnown ? data[19] : 0;
    // Con 29 B: archivo en curso de la SD y tramas ya escritas (histórico).
    const bool     sdKnown   = (length >= SLOW_TELEMETRY_SYNC_LEN);
    const uint32_t sdSession = sdKnown ? readU32LE(data, 20) : 0;
    const uint8_t  sdFile    = sdKnown ? data[24] : 0;
    const uint32_t sdFrames  = sdKnown ? readU32LE(data, 25) : 0;
    const bool     prioKnown = (length >= SLOW_TELEMETRY_PRIO_LEN);
    const uint16_t prioRaw   = prioKnown ? readU16LE(data, 29) : 0;
    // Con 34 B: estado del borrado de la microSD pedido desde el dashboard.
    const bool     eraseKnown = (length >= SLOW_TELEMETRY_ERASE_LEN);
    const uint8_t  eraseState = eraseKnown ? data[31] : 0;
    const uint16_t eraseFiles = eraseKnown ? readU16LE(data, 32) : 0;
    // Con 36 B: causa del último reinicio del Holter (alimentación, watchdog, error fatal...).
    const bool     resetKnown  = (length >= SLOW_TELEMETRY_RESET_LEN);
    const uint8_t  resetKind   = resetKnown ? data[34] : 0;
    const uint8_t  resetDetail = resetKnown ? data[35] : 0;
    // Con 42 B: resultado del último intento de presión (también si no se pudo hacer) y la próxima medición.
    const bool     nibpKnown  = (length >= SLOW_TELEMETRY_NIBP_LEN);
    const uint8_t  nibpRes    = nibpKnown ? data[36] : 0;
    const uint8_t  nibpReason = nibpKnown ? data[37] : 0;
    const uint16_t nibpSeq    = nibpKnown ? readU16LE(data, 38) : 0;
    const uint16_t nibpNext   = nibpKnown ? readU16LE(data, 40) : 0xFFFF;
    // Con 45 B: resultado del último inicio (la batería se mide al iniciar; rechazo por batería crítica).
    const bool     startKnown = (length >= SLOW_TELEMETRY_START_LEN);
    const uint8_t  startRes   = startKnown ? data[42] : 0;
    const uint8_t  startBatt  = startKnown ? data[43] : BATTERY_NO_DATA;
    const uint8_t  startSeq   = startKnown ? data[44] : 0;

    if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(NOTIFY_LOCK_WAIT_MS)) != pdTRUE) {
        return;   // se descarta este paquete (llega otro en 1 s) en vez de bloquear NimBLE
    }

    // Flanco de sesión (solo si ya se conocía el estado anterior: la primera
    // telemetría tras conectar no es un flanco). Lo que haya en cola del ECG
    // anterior ya no continúa la señal; y al INICIAR se descartan las alarmas
    // de la sesión previa (la 0x15 es del propio Nodo y se conserva).
    if (flagsKnown && g_telemetry.flags_known) {
        const bool wasSession = (g_telemetry.status_flags & SF_SESSION) != 0;
        const bool isSession  = (flags & SF_SESSION) != 0;
        if (wasSession != isSession) {
            ecg_queue_flush();
            if (isSession) telemetry_clear_alarms_except(ALM_PERDIDA_COMMS);
        }
    }
    g_telemetry.flags_known      = flagsKnown;
    g_telemetry.status_flags     = flags;
    g_telemetry.battery_pct      = battery;
    g_telemetry.heart_rate       = hr;
    g_telemetry.electrode_status = electrode;
    g_telemetry.pump_status      = pump;
    g_telemetry.valve_status     = valve;
    g_telemetry.fault_flags      = fault;
    g_telemetry.sbp              = sbp;
    g_telemetry.dbp              = dbp;
    g_telemetry.map              = map;
    g_telemetry.slow_valid       = true;
    g_telemetry.last_slow_rx_ms  = millis();
    g_telemetry.sd_known         = sdKnown;
    g_telemetry.sd_session       = sdSession;
    g_telemetry.sd_file          = sdFile;
    g_telemetry.sd_frames        = sdFrames;
    g_telemetry.sd_prio_known    = prioKnown;
    g_telemetry.sd_prio          = (uint16_t)(prioRaw & 0x7FFF);
    g_telemetry.sd_prio_over     = (prioRaw & 0x8000) != 0;
    g_telemetry.sd_erase_known   = eraseKnown;
    g_telemetry.sd_erase_state   = eraseState;
    g_telemetry.sd_erase_files   = eraseFiles;
    g_telemetry.reset_known      = resetKnown;
    g_telemetry.reset_kind       = resetKind;
    g_telemetry.reset_detail     = resetDetail;
    g_telemetry.nibp_res_known   = nibpKnown;
    g_telemetry.nibp_result      = nibpRes;
    g_telemetry.nibp_reason      = nibpReason;
    g_telemetry.nibp_seq         = nibpSeq;
    g_telemetry.nibp_next_s      = nibpNext;
    g_telemetry.start_known      = startKnown;
    g_telemetry.start_result     = startRes;
    g_telemetry.start_batt       = startBatt;
    g_telemetry.start_seq        = startSeq;
    xSemaphoreGive(g_telemetryMutex);

    if (xSemaphoreTake(g_syncMutex, pdMS_TO_TICKS(NOTIFY_LOCK_WAIT_MS)) == pdTRUE) {
        g_sync.on_holter_info(sdKnown, sdSession, sdFile, sdFrames, (uint32_t)(prioRaw & 0x7FFF));
        xSemaphoreGive(g_syncMutex);
    }
}

// SD_Sync_Data: fragmentos de una trama de la SD. Al completarse y pasar el CRC,
// si es la que sigue del pedido vigente, se encola para el WebSocket. Lo que no
// encaja se descarta: SyncCtl vuelve a pedir desde la primera trama faltante.
static void onSdSyncData(NimBLERemoteCharacteristic* /*chr*/, uint8_t* data, size_t length, bool /*isNotify*/) {
    const FrameAssembler::Result r = s_frameAsm.feed(data, length);
    if (r == FrameAssembler::BAD_CRC) {
        Serial.printf("[BLE] Histórico: trama %lu con CRC inválido (se vuelve a pedir)\n",
                      (unsigned long)s_frameAsm.frame);
        return;
    }
    if (r != FrameAssembler::COMPLETE) return;

    if (xSemaphoreTake(g_syncMutex, pdMS_TO_TICKS(NOTIFY_LOCK_WAIT_MS)) != pdTRUE) return;
    bool deliver = false;
    if (uxQueueSpacesAvailable(g_sdFrameQueue) > 0) {
        deliver = g_sync.accept(s_frameAsm.tag, s_frameAsm.frame, s_frameAsm.rank, millis());
    }
    const uint32_t session = g_sync.t_session;
    const uint8_t  file    = g_sync.t_file;
    xSemaphoreGive(g_syncMutex);
    if (!deliver) return;

    s_frameMsg.session = session;
    s_frameMsg.file    = file;
    s_frameMsg.frame   = s_frameAsm.frame;
    s_frameMsg.rank    = s_frameAsm.rank;
    memcpy(s_frameMsg.data, s_frameAsm.buf, SD_FRAME_SIZE);
    xQueueSend(g_sdFrameQueue, &s_frameMsg, 0);   // hay lugar: se comprobó antes de aceptar
}

static void onFastTelemetry(NimBLERemoteCharacteristic* /*chr*/, uint8_t* data, size_t length, bool /*isNotify*/) {
    // Modo prueba (test_ble.h): la hora de llegada se toma ANTES de cualquier otra cosa.
    const int64_t tRx = esp_timer_get_time();
    // ECG_SAMPLES_PER_PACKET muestras u16 LE consecutivas y, si el paquete mide
    // FAST_TELEMETRY_FULL_LEN, el contador de paquete del Holter al final. Un
    // paquete de 100 B (firmware anterior) se acepta sin contador. Sin mutex: va
    // a la cola de ECG, que el broadcaster vacía completa en cada ciclo.
    const bool hasSeq = (length >= FAST_TELEMETRY_FULL_LEN);
    size_t n = (hasSeq ? FAST_TELEMETRY_SAMPLE_BYTES : length) / 2;
    if (n > ECG_SAMPLES_PER_PACKET) n = ECG_SAMPLES_PER_PACKET;
    if (n == 0) return;

    uint16_t samples[ECG_SAMPLES_PER_PACKET];
    for (size_t i = 0; i < n; i++) {
        samples[i] = readU16LE(data, i * 2);
    }
    const uint16_t mcuSeq = hasSeq ? readU16LE(data, FAST_TELEMETRY_SAMPLE_BYTES) : 0;
    test_ble_on_rx(tRx, hasSeq, mcuSeq);   // sin modo prueba retorna de inmediato
    ecg_queue_push(samples, n, hasSeq, mcuSeq);
}

static void onAlarms(NimBLERemoteCharacteristic* /*chr*/, uint8_t* data, size_t length, bool /*isNotify*/) {
    // 1 byte: código de alarma nueva (o reenviada tras reconexión).
    if (length < 1) return;

    if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(NOTIFY_LOCK_WAIT_MS)) != pdTRUE) {
        Serial.println("[BLE] WARN: mutex ocupado; alarma recibida y no registrada");
        return;
    }
    telemetry_add_alarm(data[0]);
    xSemaphoreGive(g_telemetryMutex);
}

// ------------------------------------------------------------
//  Suscribe (notify) a una característica remota. Devuelve false si
//  una característica obligatoria falta o si la suscripción falla: un
//  nodo "conectado" que no recibe datos sin avisar es peor que reintentar.
//  Una característica opcional ausente se tolera.
// ------------------------------------------------------------
static bool subscribe_char(NimBLERemoteService* svc, const char* uuid,
                           notify_callback cb, bool required) {
    NimBLERemoteCharacteristic* chr = svc->getCharacteristic(uuid);
    if (chr == nullptr) {
        Serial.printf("[BLE] %s: característica no encontrada: %s\n",
                      required ? "ERROR" : "WARN", uuid);
        return !required;
    }
    // response = true: el CCC se escribe CON respuesta, así un rechazo del Holter se detecta aquí
    // (NimBLE-Arduino 1.4.x escribe sin respuesta por defecto y devolvería éxito igual).
    if (!chr->canNotify() || !chr->subscribe(true, cb, /*response=*/true)) {
        Serial.printf("[BLE] ERROR: no se pudo suscribir a %s\n", uuid);
        return false;
    }
    return true;
}

// ------------------------------------------------------------
//  Descubre el servicio del Holter, se suscribe a las características de
//  notify y entrega a ble_commands las de escritura.
// ------------------------------------------------------------
static bool discover_service_and_chars(NimBLEClient* client) {
    NimBLERemoteService* svc = client->getService(HOLTER_SERVICE_UUID);
    if (svc == nullptr) {
        Serial.println("[BLE] ERROR: servicio del Holter no encontrado");
        return false;
    }

    // Slow_Telemetry y Alarms son las mínimas indispensables para considerar
    // la conexión útil; Fast_Telemetry y las de escritura se toleran ausentes
    // en un firmware parcial del Holter.
    if (!subscribe_char(svc, CHAR_SLOW_TELEMETRY_UUID, onSlowTelemetry, /*required=*/true)) return false;
    if (!subscribe_char(svc, CHAR_ALARMS_UUID,         onAlarms,        /*required=*/true)) return false;
    if (!subscribe_char(svc, CHAR_FAST_TELEMETRY_UUID, onFastTelemetry, /*required=*/false)) return false;

    // Histórico de la SD: opcional (un Holter con firmware anterior no lo tiene).
    s_syncReqChr = svc->getCharacteristic(CHAR_SD_SYNC_REQUEST_UUID);
    s_frameAsm = FrameAssembler();
    if (s_syncReqChr != nullptr &&
        !subscribe_char(svc, CHAR_SD_SYNC_DATA_UUID, onSdSyncData, /*required=*/false)) {
        s_syncReqChr = nullptr;
    }
    if (s_syncReqChr == nullptr) {
        Serial.println("[BLE] El Holter no ofrece el histórico de la SD (firmware anterior)");
    }

    HolterChars chars;
    chars.alarmAck       = svc->getCharacteristic(CHAR_ALARM_ACK_UUID);
    chars.thresholdSetup = svc->getCharacteristic(CHAR_THRESHOLD_SETUP_UUID);
    chars.sessionControl = svc->getCharacteristic(CHAR_SESSION_CONTROL_UUID);
    commands_bind(chars);
    return true;
}

// Conecta a una dirección, espera el MTU y deja el enlace suscrito.
static bool establish_link(const NimBLEAddress& addr) {
    NimBLEClient* client = ensure_client();

    if (!client->connect(addr)) {
        return false;
    }
#ifdef ESP_PLATFORM
    // Potencia también para ESTA conexión (el controlador del ESP32 guarda una por handle; la "default" solo
    // vale para los handles a los que nunca se les fijó una).
    const uint16_t h = client->getConnId();
    if (h <= (uint16_t)ESP_BLE_PWR_TYPE_CONN_HDL8) {
        NimBLEDevice::setPower(BLE_TX_POWER, (esp_ble_power_type_t)(ESP_BLE_PWR_TYPE_CONN_HDL0 + h));
    }
#endif
    if (!prepare_link(client)) {
        return false;
    }
    if (!discover_service_and_chars(client)) {
        client->disconnect();
        return false;
    }
    return true;
}

// ------------------------------------------------------------
//  Intenta conectar por dirección MAC conocida (sin escaneo).
//  Usa el tipo de dirección persistido junto a la MAC (ver
//  load_saved_mac/save_mac) en vez de asumir BLE_ADDR_PUBLIC.
// ------------------------------------------------------------
static bool connect_by_mac(const String& mac) {
    NimBLEAddress addr(mac.c_str(), s_savedMacType);

    Serial.printf("[BLE] Conectando por MAC guardada: %s (tipo %u)\n",
                  mac.c_str(), (unsigned)s_savedMacType);
    if (!establish_link(addr)) {
        Serial.println("[BLE] Conexión por MAC falló");
        return false;
    }
    return true;
}

// ------------------------------------------------------------
//  Escanea buscando el Holter por nombre o servicio y conecta al primer
//  dispositivo que coincida. Si tiene éxito, persiste la MAC junto con su
//  tipo de dirección.
// ------------------------------------------------------------
static bool scan_and_connect() {
    Serial.println("[BLE] Escaneando...");

    // NimBLE-Arduino 1.4.x: el escaneo es bloqueante vía start(), y los
    // resultados se recuperan después con getResults(). getDevice(i) devuelve
    // el objeto POR VALOR y sus métodos no son const, por lo que se guarda en
    // una variable local no-const.
    NimBLEScan* scan = NimBLEDevice::getScan();
    scan->setActiveScan(true);
    scan->setInterval(SCAN_INTERVAL_MS);
    scan->setWindow(SCAN_WINDOW_MS);
    scan->start(SCAN_TIME_SEC, false);
    NimBLEScanResults results = scan->getResults();

    for (int i = 0; i < results.getCount(); i++) {
        NimBLEAdvertisedDevice dev = results.getDevice(i);

        bool nameMatches = dev.haveName() &&
            (dev.getName().find(HOLTER_DEVICE_NAME) != std::string::npos);
        bool serviceMatches = dev.isAdvertisingService(NimBLEUUID(HOLTER_SERVICE_UUID));

        if (!nameMatches && !serviceMatches) continue;

        Serial.printf("[BLE] Holter encontrado: %s\n", dev.getAddress().toString().c_str());

        // Se conecta por dirección (no por puntero al objeto local, que dejaría
        // de existir al salir de este scope).
        if (!establish_link(dev.getAddress())) {
            Serial.println("[BLE] Falló la conexión tras el escaneo");
            continue;
        }

        String  mac     = String(dev.getAddress().toString().c_str());
        uint8_t macType = dev.getAddress().getType();
        // Un Holter distinto del conocido tiene sus propios umbrales: los "últimos enviados"
        // que el Nodo recuerda (NVS) ya no valen.
        if (s_savedMac.length() > 0 && !mac.equalsIgnoreCase(s_savedMac)) {
            alarm_table_reset_known();
        }
        save_mac(mac, macType);
        s_savedMac     = mac;
        s_savedMacType = macType;

        scan->clearResults();
        return true;
    }

    scan->clearResults();
    return false;
}

// ------------------------------------------------------------
//  Un ciclo de intento de conexión: primero por MAC guardada
//  (rápido, sin escaneo completo), y si no hay MAC guardada o
//  falla, escanea. Marca la conexión bajo mutex al terminar.
// ------------------------------------------------------------
static void attempt_connect(bool tryMac) {
    bool connected = false;

    // Conexión directa por MAC solo en el primer intento de cada búsqueda: iniciar una conexión ocupa el radio
    // todo el plazo (5 s) y, si el Holter está apagado, no sirve repetirla; el escaneo también lo encuentra.
    if (tryMac && s_savedMac.length() > 0) {
        connected = connect_by_mac(s_savedMac);
    }

    if (!connected) {
        connected = scan_and_connect();
    }

    if (connected) {
        if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(1000)) == pdTRUE) {
            g_telemetry.connected = true;
            xSemaphoreGive(g_telemetryMutex);
        }
        Serial.println("[BLE] Conectado y suscrito al Holter");
    }
}

// ------------------------------------------------------------
//  Histórico: manda el próximo pedido al Holter cuando corresponde
//  (SyncCtl.poll). Prioridad baja de hecho: corre entre comandos del
//  cuidador, que siempre se atienden primero, y nunca hay más de un pedido
//  en vuelo.
// ------------------------------------------------------------
static void sync_tick(bool linkOk) {
    SyncRequest req;
    bool send = false;

    if (xSemaphoreTake(g_syncMutex, pdMS_TO_TICKS(20)) != pdTRUE) return;
    send = g_sync.poll(millis(), linkOk && s_syncReqChr != nullptr, g_wsClients,
                       (unsigned)uxQueueSpacesAvailable(g_sdFrameQueue), req);
    xSemaphoreGive(g_syncMutex);
    if (!send) return;

    uint8_t payload[SD_SYNC_REQ_LEN];
    sync_request_encode(req, payload);
    if (!s_syncReqChr->writeValue(payload, sizeof(payload), /*response=*/true)) {
        Serial.printf("[BLE] Histórico: el Holter rechazó el pedido %s desde %lu\n",
                      req.prio ? "prioritario" : "en orden", (unsigned long)req.start);
        if (xSemaphoreTake(g_syncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            g_sync.on_request_failed(millis());
            xSemaphoreGive(g_syncMutex);
        }
    }
}

// ------------------------------------------------------------
//  Task_BLE_Client
// ------------------------------------------------------------
static void bleClientTask(void* /*param*/) {
    NimBLEDevice::init("");

    // MTU preferido: NimBLE lo propone al Holter apenas se conecta.
    NimBLEDevice::setMTU(BLE_PREFERRED_MTU);

    // Árbitro de coexistencia del ESP32: equilibrado mientras busca; con enlace, según COEX_PREFER_BLE_WITH_LINK (set_coex).
    set_coex(false);

#ifdef ESP_PLATFORM
    // Potencia de transmisión máxima para el escaneo, las conexiones nuevas y lo demás (ver BLE_TX_POWER).
    NimBLEDevice::setPower(BLE_TX_POWER, ESP_BLE_PWR_TYPE_DEFAULT);
    NimBLEDevice::setPower(BLE_TX_POWER, ESP_BLE_PWR_TYPE_SCAN);
    NimBLEDevice::setPower(BLE_TX_POWER, ESP_BLE_PWR_TYPE_ADV);
    Serial.printf("[BLE] Potencia TX: %d dBm\n", NimBLEDevice::getPower(ESP_BLE_PWR_TYPE_DEFAULT));
#endif

    s_savedMac = load_saved_mac();

    uint8_t  backoffIdx = 0;
    bool     wasConnected = false;   // para contar las caídas del enlace (no los intentos fallidos)
    uint32_t lastRssiMs = 0;

    for (;;) {
        bool isConnected = (s_client != nullptr) && s_client->isConnected();

        if (wasConnected && !isConnected) {
            wasConnected = false;
            if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                g_telemetry.link_drops++;
                xSemaphoreGive(g_telemetryMutex);
            }
            Serial.println("[BLE] Enlace con el Holter perdido");
        }

        if (!isConnected) {
            // Sin enlace nada de lo anterior es vigente: se anulan los valores
            // (el dashboard muestra "--"), se vacía el ECG pendiente y se
            // descartan los comandos en cola para que no se ejecuten por
            // sorpresa al reconectar (web_server ya rechaza los nuevos).
            telemetry_mark_disconnected();
            ecg_queue_flush();
            commands_drain_pending();
            s_syncReqChr = nullptr;
            sync_tick(false);   // sin enlace: el pedido en vuelo se da por perdido

            set_coex(false);
            attempt_connect(backoffIdx == 0);

            isConnected = (s_client != nullptr) && s_client->isConnected();

            if (!isConnected) {
                uint32_t waitMs = kBackoffStepsMs[backoffIdx];
                if (backoffIdx < CONNECT_RETRY_STEPS - 1) backoffIdx++;
                Serial.printf("[BLE] Reintentando en %lu ms\n", (unsigned long)waitMs);
                vTaskDelay(pdMS_TO_TICKS(waitMs));
                continue;
            }

            backoffIdx = 0; // conexión exitosa: resetear backoff
            wasConnected = true;
            set_coex(true);
            lastRssiMs = 0;  // primera lectura de RSSI enseguida
        }

        // RSSI de la conexión (lectura local al controlador, sin tráfico de radio).
        if ((uint32_t)(millis() - lastRssiMs) >= RSSI_PERIOD_MS) {
            lastRssiMs = millis();
            const int rssi = s_client->getRssi();   // 0 = sin dato
            if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                g_telemetry.rssi_valid = (rssi < 0 && rssi > -128);
                g_telemetry.rssi_dbm   = (int8_t)rssi;
                xSemaphoreGive(g_telemetryMutex);
            }
        }

        // Conectado: espera un comando (despierta apenas llega uno) o, como
        // máximo, BLE_LOOP_WAIT_MS para volver a comprobar el enlace. Las
        // notificaciones llegan por callback y no pasan por aquí.
        GattWriteRequest req;
        if (xQueueReceive(g_gattWriteQueue, &req, pdMS_TO_TICKS(BLE_LOOP_WAIT_MS)) == pdTRUE) {
            commands_process(req);
        } else {
            sync_tick(true);    // sin comandos pendientes: lugar para el histórico
        }
    }
}

void ble_client_start() {
    xTaskCreatePinnedToCore(
        bleClientTask,
        "BLE_Client",
        8192,
        nullptr,
        3,      // prioridad alta
        nullptr,
        0       // Núcleo 0
    );
}