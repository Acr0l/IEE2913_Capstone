#include "shared_state.h"
#include "alarm_table.h"

// ============================================================
//  Definición de las variables globales declaradas extern en
//  shared_state.h (una sola unidad de traducción, para evitar ODR).
// ============================================================
Telemetry g_telemetry;
SemaphoreHandle_t g_telemetryMutex = nullptr;
QueueHandle_t g_gattWriteQueue = nullptr;
QueueHandle_t g_ecgQueue = nullptr;
volatile uint32_t g_ecgDropped = 0;
SyncCtl g_sync;
SemaphoreHandle_t g_syncMutex = nullptr;
QueueHandle_t g_sdFrameQueue = nullptr;
volatile uint32_t g_wsClients = 0;
volatile uint32_t g_syncWsFrames = 0;

// Cola de comandos GATT (ACK, umbrales, sesión). No necesita ser grande:
// el cuidador interactúa a ritmo humano.
#define GATT_WRITE_QUEUE_LEN 8

#define TELEMETRY_LOCK_WAIT_MS 1000

void telemetry_init() {
    g_telemetryMutex = xSemaphoreCreateMutex();
    g_gattWriteQueue = xQueueCreate(GATT_WRITE_QUEUE_LEN, sizeof(GattWriteRequest));
    g_ecgQueue       = xQueueCreate(ECG_QUEUE_LEN, sizeof(EcgPacket));
    g_syncMutex      = xSemaphoreCreateMutex();
    g_sdFrameQueue   = xQueueCreate(SD_FRAME_QUEUE_LEN, sizeof(SdFrameMsg));

    if (g_telemetryMutex == nullptr || g_gattWriteQueue == nullptr || g_ecgQueue == nullptr ||
        g_syncMutex == nullptr || g_sdFrameQueue == nullptr) {
        // Sin estas estructuras ninguna tarea puede funcionar: reiniciar es
        // mejor que arrancar a medias.
        Serial.println("[shared_state] ERROR: sin memoria para mutex o colas; reiniciando");
        delay(1000);
        ESP.restart();
    }
    alarm_table_init();
    // g_telemetry es global y arranca en cero: sin conexión, sin alarmas.
}

void telemetry_add_alarm(uint8_t code) {
    for (uint8_t i = 0; i < g_telemetry.active_alarm_count; i++) {
        if (g_telemetry.active_alarms[i] == code) {
            return; // ya está activa, no duplicar
        }
    }
    if (g_telemetry.active_alarm_count < MAX_ACTIVE_ALARMS) {
        g_telemetry.active_alarms[g_telemetry.active_alarm_count++] = code;
    } else {
        Serial.println("[shared_state] WARN: buffer de alarmas activas lleno");
    }
}

void telemetry_remove_alarm(uint8_t code) {
    for (uint8_t i = 0; i < g_telemetry.active_alarm_count; i++) {
        if (g_telemetry.active_alarms[i] == code) {
            // Compactar el arreglo desplazando el resto un lugar.
            for (uint8_t j = i; j < g_telemetry.active_alarm_count - 1; j++) {
                g_telemetry.active_alarms[j] = g_telemetry.active_alarms[j + 1];
            }
            g_telemetry.active_alarm_count--;
            return;
        }
    }
}

void telemetry_clear_alarms_except(uint8_t keep) {
    uint8_t n = 0;
    for (uint8_t i = 0; i < g_telemetry.active_alarm_count; i++) {
        if (g_telemetry.active_alarms[i] == keep) g_telemetry.active_alarms[n++] = keep;
    }
    g_telemetry.active_alarm_count = n;
}

void telemetry_mark_disconnected() {
    if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(TELEMETRY_LOCK_WAIT_MS)) != pdTRUE) {
        Serial.println("[shared_state] WARN: mutex ocupado; no se pudo marcar la desconexión");
        return;
    }
    g_telemetry.connected       = false;
    g_telemetry.slow_valid      = false;
    g_telemetry.flags_known     = false;
    g_telemetry.status_flags    = 0;
    g_telemetry.sd_known        = false;
    g_telemetry.sd_erase_known  = false;
    g_telemetry.reset_known     = false;
    g_telemetry.nibp_res_known  = false;
    g_telemetry.rssi_valid      = false;   // link_drops se conserva: es la estadística del enlace
    // Sin enlace no hay medición vigente: se anulan los valores en vez de
    // congelar los últimos como si fueran actuales (el JSON los publica como null).
    g_telemetry.battery_pct      = 0;
    g_telemetry.heart_rate       = 0;
    g_telemetry.electrode_status = 0;
    g_telemetry.pump_status      = 0;
    g_telemetry.valve_status     = 0;
    g_telemetry.fault_flags      = 0;
    g_telemetry.sbp = g_telemetry.dbp = g_telemetry.map = 0.0f;
    xSemaphoreGive(g_telemetryMutex);
}

// ------------------------------------------------------------
//  Comando de sesión en curso (ver shared_state.h). Escalares de 32 bits
//  alineados: lectura y escritura atómicas en el ESP32. El handler HTTP
//  (async_tcp) comprueba y marca en la misma tarea, así que no hay carrera
//  entre dos clics; telemetry_report_cmd (Task_BLE_Client) solo los libera.
// ------------------------------------------------------------
static volatile uint32_t s_sessionPendingSince = 0;   // millis() al encolar; 0 = ninguno
static volatile uint32_t s_sessionBusyUntil    = 0;   // millis() hasta el que el Holter está ocupado; 0 = no

void session_cmd_mark_enqueued() {
    uint32_t now = millis();
    s_sessionPendingSince = now ? now : 1;   // 0 significa "ninguno"
}

bool session_cmd_busy(uint32_t nowMs) {
    uint32_t since = s_sessionPendingSince;
    if (since != 0 && (uint32_t)(nowMs - since) < SESSION_PENDING_MAX_MS) return true;
    uint32_t until = s_sessionBusyUntil;
    return until != 0 && (int32_t)(until - nowMs) > 0;
}

void telemetry_report_cmd(GattWriteType type, bool ok, CmdReason reason) {
    if (type == GattWriteType::SESSION_CONTROL) {
        s_sessionPendingSince = 0;
        if (ok) {
            uint32_t until = millis() + SESSION_BUSY_MS;
            s_sessionBusyUntil = until ? until : 1;
        }
    }
    if (xSemaphoreTake(g_telemetryMutex, pdMS_TO_TICKS(TELEMETRY_LOCK_WAIT_MS)) != pdTRUE) {
        Serial.println("[shared_state] ERROR: mutex ocupado; resultado de comando perdido");
        return;
    }
    uint32_t seq = ++g_telemetry.cmd_seq;
    CmdResult& r = g_telemetry.cmd_ring[seq % CMD_RESULT_RING_LEN];
    r.seq    = seq;
    r.ms     = millis();
    r.type   = (uint8_t)type;
    r.ok     = ok;
    r.reason = ok ? (uint8_t)CmdReason::NONE : (uint8_t)reason;
    xSemaphoreGive(g_telemetryMutex);
}

// ------------------------------------------------------------
//  Cola de ECG.
// ------------------------------------------------------------
void ecg_queue_push(const uint16_t* samples, size_t count, bool hasMcuSeq, uint16_t mcuSeq) {
    static uint32_t s_seq = 0;   // solo lo toca el productor (callback BLE)

    if (count == 0) return;
    if (count > ECG_SAMPLES_PER_PACKET) count = ECG_SAMPLES_PER_PACKET;

    EcgPacket pkt;
    pkt.seq         = ++s_seq;
    pkt.has_mcu_seq = hasMcuSeq;
    pkt.mcu_seq     = hasMcuSeq ? mcuSeq : 0;
    pkt.count       = (uint8_t)count;
    memcpy(pkt.samples, samples, count * sizeof(uint16_t));

    if (xQueueSend(g_ecgQueue, &pkt, 0) != pdTRUE) {
        EcgPacket oldest;
        xQueueReceive(g_ecgQueue, &oldest, 0);   // hace sitio descartando el más antiguo
        g_ecgDropped++;
        xQueueSend(g_ecgQueue, &pkt, 0);
    }
}

void ecg_queue_flush() {
    xQueueReset(g_ecgQueue);
}
