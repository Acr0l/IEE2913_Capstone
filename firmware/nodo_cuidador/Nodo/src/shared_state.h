#pragma once
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include "holter_protocol.h"
#include "sd_sync.h"

// ============================================================
//  Estado compartido entre tareas (Sección 3 del documento).
//
//  Hay tres canales, según la naturaleza del dato:
//   - Telemetry (bajo g_telemetryMutex): el último valor de cada magnitud.
//   - g_ecgQueue: el ECG, que NO puede perderse por sobrescritura, así que
//     viaja como cola de paquetes y no como "último valor".
//   - g_gattWriteQueue: comandos del cuidador hacia el Holter.
//
//  Quién escribe Telemetry (siempre bajo el mutex):
//   - Task_BLE_Client y los callbacks de notificación (que corren en la
//     tarea host de NimBLE, no en Task_BLE_Client).
//   - Task_Heartbeat, solo active_alarms (alarma local 0x15).
//  Lectores: Task_WS_Broadcaster y los handlers HTTP.
// ============================================================

#define MAX_ACTIVE_ALARMS 16

// Sin Slow_Telemetry durante este tiempo se considera pérdida de comunicación:
// Task_Heartbeat levanta la alarma 0x15 y el dashboard deja de mostrar los
// valores (que ya no son vigentes).
#define HEARTBEAT_TIMEOUT_MS 10000

// ------------------------------------------------------------
//  Comandos hacia el Holter.
// ------------------------------------------------------------
enum class GattWriteType : uint8_t {
    ALARM_ACK       = 1,
    THRESHOLD_SETUP = 2,
    SESSION_CONTROL = 3   // stop (1 B), start con la hora del navegador (8 B) o borrado de la SD (1 B)
};
// Espejo en data/app.js (CMD_*): mantener en sincronía.

// Causa de un comando fallido (cmd_reason en el JSON). Los rechazos que el
// Nodo decide ANTES de enviar (hora inválida, batería crítica, ocupado, valor
// fuera de rango) no pasan por aquí: salen como respuesta HTTP con su mensaje.
enum class CmdReason : uint8_t {
    NONE        = 0,
    // 1 reservado (sin uso)
    EXPIRED     = 2,  // se perdió la conexión o el comando esperó demasiado
    REJECTED    = 3,  // el Holter rechazó la escritura (cualquier error ATT)
    UNAVAILABLE = 4   // característica ausente en el Holter conectado
};
// Espejo en data/app.js (CMD_REASON_TEXT): mantener en sincronía.

#define GATT_WRITE_MAX_PAYLOAD 16

// Un comando que espera más que esto en la cola ya no se ejecuta. El dashboard
// espera el resultado CMD_TIMEOUT_MS (data/app.js) > esto + la duración de la
// escritura; si se cambia uno, revisar el otro.
#define GATT_WRITE_MAX_AGE_MS 5000

struct GattWriteRequest {
    GattWriteType type;
    uint8_t       payload[GATT_WRITE_MAX_PAYLOAD];
    uint8_t       len;
    uint32_t      enq_ms;   // millis() al encolar
};

extern QueueHandle_t g_gattWriteQueue;

// Resultado de un comando ya ejecutado. Se guardan los últimos
// CMD_RESULT_RING_LEN para que dos resultados seguidos no se pisen; cada uno
// se publica en el WebSocket durante CMD_RESULT_TTL_MS (menor que el timeout
// del dashboard) y el navegador los distingue por seq.
#define CMD_RESULT_RING_LEN 4
#define CMD_RESULT_TTL_MS   6000

struct CmdResult {
    uint32_t seq;      // 1, 2, 3... (0 = ranura vacía)
    uint32_t ms;       // millis() al registrarse
    uint8_t  type;     // GattWriteType
    bool     ok;
    uint8_t  reason;   // CmdReason (NONE si ok)
};

// ------------------------------------------------------------
//  Telemetría compartida.
// ------------------------------------------------------------
struct Telemetry {
    bool     connected;              // enlace BLE con el Holter establecido
    bool     slow_valid;             // llegó Slow_Telemetry desde la última conexión
    uint32_t last_slow_rx_ms;        // millis() del último Slow_Telemetry (0 = nunca); lo usa Task_Heartbeat

    uint8_t  battery_pct;
    uint16_t heart_rate;             // 0 = FC NO VÁLIDA (sin dato), NO "0 lpm"; el Holter la envía así
    uint8_t  electrode_status;       // 0 = ok, !=0 = lead-off
    uint8_t  pump_status;
    uint8_t  valve_status;
    uint8_t  fault_flags;            // FAULT_BIT_*: alarmas ACTIVAS del Holter, con o sin ACK
    float    sbp, dbp, map;          // pueden ser NaN si el Holter lo envía; el JSON los entrega como null

    uint8_t  active_alarms[MAX_ACTIVE_ALARMS];
    uint8_t  active_alarm_count;

    // Slow_Telemetry[19] (SF_* en holter_protocol.h). flags_known = false si el
    // Holter envía paquetes de 19 B (sin flags) o no hay telemetría vigente.
    bool     flags_known;
    uint8_t  status_flags;

    // Slow_Telemetry[20..28] (solo con paquetes de 29 B): archivo en curso de la SD
    // del Holter y tramas de 512 B ya escritas. sd_known = false sin ese dato.
    bool     sd_known;
    uint32_t sd_session;     // 0 = el Holter no tiene archivo legible
    uint8_t  sd_file;
    uint32_t sd_frames;
    bool     sd_prio_known;  // el Holter informa su índice prioritario (paquete de 31 B)
    uint16_t sd_prio;        // tramas no-ECG en ese índice
    bool     sd_prio_over;   // el índice se llenó (lo posterior llega solo en orden)
    bool     sd_erase_known; // el Holter informa el borrado de la SD (paquete de 34 B)
    uint8_t  sd_erase_state; // SD_ERASE_*
    uint16_t sd_erase_files; // archivos .BIN borrados en el último borrado
    bool     nibp_res_known; // el Holter informa el resultado de cada intento de presión (paquete de 42 B)
    uint8_t  nibp_result;    // NIBP_RES_*
    uint8_t  nibp_reason;
    uint16_t nibp_seq;       // +1 por intento terminado
    uint16_t nibp_next_s;    // s hasta la próxima medición planificada; 0xFFFF = sin dato
    bool     start_known;    // el Holter informa el resultado del inicio (paquete de 45 B)
    uint8_t  start_result;   // START_RES_*
    uint8_t  start_batt;     // batería medida al iniciar (%); 0xFF = sin lectura
    uint8_t  start_seq;      // +1 por inicio procesado
    bool     reset_known;    // el Holter informa la causa de su último reinicio (paquete de 36 B)
    uint8_t  reset_kind;     // RESET_KIND_* (holter_protocol.h)
    uint8_t  reset_detail;

    // Calidad del enlace BLE (la mide Task_BLE_Client; para probar el alcance en terreno).
    bool     rssi_valid;
    int8_t   rssi_dbm;       // RSSI de la conexión visto por el Nodo
    uint32_t link_drops;     // enlaces que se cayeron desde que arrancó el Nodo (no cuenta intentos fallidos)

    uint32_t  cmd_seq;                          // seq del último resultado
    CmdResult cmd_ring[CMD_RESULT_RING_LEN];    // ranura = seq % CMD_RESULT_RING_LEN
};

extern Telemetry g_telemetry;
extern SemaphoreHandle_t g_telemetryMutex;

// Inicializa mutex y colas. Si no hay memoria para crearlos reinicia el equipo.
void telemetry_init();

// Las dos funciones de alarmas suponen el mutex YA tomado por el llamador.
void telemetry_add_alarm(uint8_t code);      // agrega si no está repetida
void telemetry_remove_alarm(uint8_t code);   // al confirmar ACK o restablecerse el enlace
void telemetry_clear_alarms_except(uint8_t keep);  // al iniciar una sesión nueva

// Estado "sin Holter": nada de lo anterior es vigente. Toma el mutex.
void telemetry_mark_disconnected();

// Registra el resultado bajo el mutex (esperan hasta 1 s y avisan por Serial si
// no lo consiguen, en vez de descartar en silencio).
void telemetry_report_cmd(GattWriteType type, bool ok, CmdReason reason);

// ------------------------------------------------------------
//  Comando de sesión en curso. Un start/stop se rechaza si hay otro en cola o
//  ejecutándose, o si se ejecutó hace menos de SESSION_BUSY_MS (el Holter aún
//  está arrancando o deteniendo; su ATT responde OK antes de terminar).
//  Lo marcan el handler HTTP (al encolar) y telemetry_report_cmd (al terminar).
// ------------------------------------------------------------
#define SESSION_BUSY_MS        1500
#define SESSION_PENDING_MAX_MS 10000   // red de seguridad: un pendiente no bloquea para siempre

void session_cmd_mark_enqueued();
bool session_cmd_busy(uint32_t nowMs);

// ------------------------------------------------------------
//  ECG: cola de paquetes de Fast_Telemetry (productor: callback BLE en la
//  tarea host de NimBLE; consumidor: Task_WS_Broadcaster).
//  Con la cola llena se descarta el paquete MÁS ANTIGUO y se cuenta en
//  g_ecgDropped; el hueco queda marcado por el salto de seq. Un paquete perdido
//  ANTES de llegar al Nodo (en el Holter o en el aire) lo marca el salto de
//  mcu_seq (ver ecg_gap.h).
// ------------------------------------------------------------
struct EcgPacket {
    uint32_t seq;                              // contador del Nodo, +1 por paquete recibido
    bool     has_mcu_seq;                      // el paquete traía el contador del Holter (102 B)
    uint16_t mcu_seq;                          // contador del Holter (módulo 65536); solo si has_mcu_seq
    uint8_t  count;                            // muestras válidas (<= ECG_SAMPLES_PER_PACKET)
    uint16_t samples[ECG_SAMPLES_PER_PACKET];
};

#define ECG_QUEUE_LEN 16   // 3,2 s de ECG a 5 paquetes/s

extern QueueHandle_t g_ecgQueue;
extern volatile uint32_t g_ecgDropped;   // paquetes descartados por cola llena (solo diagnóstico)

void ecg_queue_push(const uint16_t* samples, size_t count, bool hasMcuSeq, uint16_t mcuSeq);
void ecg_queue_flush();

// ------------------------------------------------------------
//  Histórico de la SD (src/sd_sync.h, SINCRONIZACION_HISTORICO.md).
//   - g_sync (bajo g_syncMutex): qué pidió el navegador, qué tiene el Holter y
//     el pedido en vuelo. Lo tocan Task_BLE_Client (pedidos), el callback de
//     SD_Sync_Data (tarea host de NimBLE), el handler HTTP de /api/sync y
//     Task_WS_Broadcaster (estado para el JSON).
//   - g_sdFrameQueue: tramas completas y validadas, del callback BLE al
//     WebSocket. Si se llena, la trama no se acepta y se vuelve a pedir.
//   - g_wsClients: clientes WebSocket conectados (sin clientes no se pide nada:
//     el Nodo no guarda el histórico, solo lo retransmite).
// ------------------------------------------------------------
struct SdFrameMsg {
    uint32_t session;
    uint8_t  file;
    uint32_t frame;
    uint32_t rank;           // rango prioritario o SD_SYNC_RANK_NONE
    uint8_t  data[SD_FRAME_SIZE];
};

#define SD_FRAME_QUEUE_LEN 8   // = SYNC_BATCH_FRAMES: un pedido entero cabe (~4 KB)

extern SyncCtl g_sync;
extern SemaphoreHandle_t g_syncMutex;
extern QueueHandle_t g_sdFrameQueue;
extern volatile uint32_t g_wsClients;
extern volatile uint32_t g_syncWsFrames;   // tramas enviadas al navegador (estadística)
