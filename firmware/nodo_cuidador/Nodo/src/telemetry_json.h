#pragma once
#include <Arduino.h>
#include "shared_state.h"

// ============================================================
//  Serialización de la telemetría al JSON que consume data/app.js.
//
//  Campos del mensaje WebSocket (el dashboard depende de estos nombres):
//    connected   bool   enlace BLE con el Holter
//    valid       bool   hay datos lentos vigentes (conectado y < HEARTBEAT_TIMEOUT_MS)
//    battery, hr, electrode, pump, valve, fault, sbp, dbp, map
//                       number o null (null = sin dato; nunca se publica un
//                       valor "nominal" inventado cuando no hay Holter ni con
//                       el Holter en reposo: sin sesión todo va en null)
//    session     bool|null  monitoreo en curso (null = desconocido: sin datos
//                       vigentes o Holter con paquetes de 19 B, sin flags)
//    time_prog   bool|null  hora programada en el RTC del Holter al iniciar
//    sd          bool|null  SD grabando
//    sd_err      bool|null  error de SD
//    settling    bool|null  estabilizando el ECG tras el inicio
//    interrupted bool|null  la sesión anterior la cortó un reinicio del Holter
//    nibp_measuring  bool|null  ciclo de presión en curso (PAS/PAD/PAM van en null mientras mide)
//    nibp_last_valid bool|null  el último ciclo terminó con valores válidos. SOLO es significativo
//                       en el flanco de bajada de nibp_measuring (el bit se actualiza al terminar
//                       el ciclo): el Nodo no tiene reloj, así que la hora de la última lectura
//                       la toma el navegador en ese flanco (app.js).
//    ecg        [u16]  muestras NUEVAS desde el mensaje anterior (puede ir vacío)
//    ecg_gap     bool   hubo un salto de paquetes antes de estas muestras
//    cmd_seq     number seq del último resultado de comando (línea base del navegador)
//    cmds        [{seq,type,ok,reason}] resultados recientes, orden ascendente
//    alarms      [u8]   códigos de alarma activos
//    sd_session  number|null  archivo en curso de la SD del Holter (session_id = hora de
//                       inicio); null sin dato o sin archivo legible. Con sd_file y
//                       sd_frames (tramas de 512 B ya escritas) el navegador sabe qué
//                       le falta del histórico.
//    sd_file     number|null
//    sd_frames   number|null
//    sd_prio     number|null  tramas no-ECG (presión, eventos) en el índice prioritario
//                       del Holter: se copian ANTES que el ECG. null si el Holter no lo informa.
//    sd_prio_over bool|null  el índice prioritario se llenó
//    sd_erase    {state, files}|null  borrado de la microSD pedido con POST /api/sd_erase:
//                       state "idle" | "running" | "ok" | "fail", files = .BIN borrados.
//                       null sin telemetría vigente o con un Holter que no lo informa.
//    rssi        number|null  RSSI del enlace visto por el Nodo (dBm); null sin conexión
//    link_drops  number  caídas del enlace BLE desde que arrancó el Nodo
//    nibp_last   {result, reason, seq}|null  último intento de presión (NIBP_RES_*, motivo y
//                       contador de intentos; holter_protocol.h)
//    nibp_next_s number|null  s hasta la próxima medición planificada (null sin sesión planificada)
//    start       {result, batt, seq}|null  último pedido de inicio (START_RES_*, batería medida
//                       al iniciar en % o null, contador de inicios)
//    reset       {kind, detail}|null  causa del último reinicio del Holter (RESET_KIND_*)
//    sync        {target, session, file, next, pnext, active, bps} estado del retransmisor
//                       del histórico (src/sd_sync.h): lo que pidió el navegador, la
//                       próxima trama que se entregará, si hay un pedido en vuelo y el
//                       caudal medido hacia el navegador (B/s).
//    ecg_seqs    [u16]  solo en modo prueba (test_mode.h): contador del Holter de cada paquete
//                       de ECG del lote, al final del mensaje.
//  Además, por el mismo WebSocket viajan mensajes BINARIOS con las tramas del
//  histórico (SYNC_WS_MSG_LEN B: 'S' | versión 2 | session u32 | file u8 | trama u32 |
//  rango u32 (prioritario, o 0xFFFFFFFF) | 512 B de la trama tal como está en la SD).
// ============================================================

// Máximo de paquetes de ECG por mensaje. Si se acumulan más (cliente lento),
// el resto sale en los ciclos siguientes.
#define ECG_BATCH_MAX_PACKETS 8

struct EcgBatch {
    uint16_t samples[ECG_BATCH_MAX_PACKETS * ECG_SAMPLES_PER_PACKET];
    size_t   count;   // muestras válidas
    bool     gap;     // los paquetes no continúan al último entregado
    // Contador del Holter de cada paquete del lote que lo traía, en orden (modo prueba: "ecg_seqs").
    uint16_t seqs[ECG_BATCH_MAX_PACKETS];
    uint8_t  nseq;
};

// Vacía de g_ecgQueue hasta ECG_BATCH_MAX_PACKETS paquetes. Un solo
// consumidor (Task_WS_Broadcaster).
void ecg_batch_drain(EcgBatch& batch);

// Estado del retransmisor del histórico (copia de g_sync para el JSON).
struct SyncStatus {
    bool     target   = false;
    uint32_t session  = 0;
    uint8_t  file     = 0;
    uint32_t next     = 0;
    uint32_t pnext    = 0;
    bool     active   = false;
    uint32_t bps      = 0;
};

// nowMs = millis() del momento del envío. sync = nullptr omite el campo "sync".
// withSeqs = modo prueba encendido (test_mode.h): agrega AL FINAL "ecg_seqs" [u16], el contador del
// Holter de cada paquete del lote, en orden. Con false el JSON es exactamente el de siempre.
String telemetry_to_json(const Telemetry& t, const EcgBatch& ecg, uint32_t nowMs,
                         const SyncStatus* sync = nullptr, bool withSeqs = false);
