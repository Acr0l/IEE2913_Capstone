#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// ============================================================
//  Histórico de la SD: lógica pura (sin Arduino, NimBLE ni FreeRTOS),
//  probada en el PC (test/host/test_nodo_host.cpp).
//
//  Camino completo (SINCRONIZACION_HISTORICO.md en la carpeta MCU):
//    navegador --POST /api/sync {session, file, from, prio}--> Nodo (SyncCtl.set_target)
//    Nodo --SD_Sync_Request (13 B)--> Holter, de a SYNC_BATCH_FRAMES tramas: PRIMERO las
//          prioritarias (presión, eventos; op 2, por rango del índice del Holter) y después el
//          ECG en orden (op 1). Así la presión llega completa aunque el ECG esté muy atrasado.
//    Holter --SD_Sync_Data (fragmentos)--> Nodo (FrameAssembler: arma y valida CRC)
//    Nodo --WebSocket binario (SYNC_WS_MSG_LEN)--> navegador (IndexedDB)
//  El Nodo no guarda nada: solo retransmite. Quien recuerda qué tiene es el navegador.
// ============================================================

#define SD_FRAME_SIZE        512
#define SD_SYNC_CHUNK_HDR    11      // [tag u8][trama u32][offset u16][rango u32]
#define SD_SYNC_RANK_NONE    0xFFFFFFFFu   // trama pedida en orden (no por el índice prioritario)
#define SD_SYNC_REQ_LEN      13
#define SYNC_BATCH_FRAMES    8       // tramas por pedido al Holter (4 KB)
#define SYNC_STALL_MS        4000    // un pedido sin avance en este tiempo se repite desde la primera faltante

// Mensaje binario del WebSocket: 'S' | versión | session u32 | file u8 | trama u32 | rango u32 | 512 B
#define SYNC_WS_MAGIC        0x53
#define SYNC_WS_VERSION      2
#define SYNC_WS_HDR_LEN      15
#define SYNC_WS_MSG_LEN      (SYNC_WS_HDR_LEN + SD_FRAME_SIZE)

static inline uint16_t sd_crc16_ccitt(const uint8_t* d, size_t n) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)d[i] << 8;
        for (int b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
    return crc;
}

// Sync 0xA5 y CRC de los bytes 0..509 en 510..511 (LE), igual que sdf_frame_ok() del Holter.
static inline bool sd_frame_ok(const uint8_t* f) {
    if (f[0] != 0xA5) return false;
    const uint16_t crc = (uint16_t)(f[510] | ((uint16_t)f[511] << 8));
    return crc == sd_crc16_ccitt(f, 510);
}

static inline uint32_t sd_rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void sd_wr32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// ------------------------------------------------------------
//  Reensamblado de una trama a partir de los fragmentos de SD_Sync_Data.
//  El Holter manda los fragmentos de una trama en orden (offset 0, n, 2n...).
//  Un fragmento fuera de orden o de otra trama descarta lo acumulado.
// ------------------------------------------------------------
struct FrameAssembler {
    uint8_t  tag   = 0;
    uint32_t frame = 0;
    uint32_t rank  = SD_SYNC_RANK_NONE;
    uint16_t filled = 0;
    bool     active = false;
    uint8_t  buf[SD_FRAME_SIZE];

    enum Result { PARTIAL, COMPLETE, BAD_CRC, DISCARDED };

    Result feed(const uint8_t* chunk, size_t len) {
        if (len <= SD_SYNC_CHUNK_HDR) return DISCARDED;
        const uint8_t  t   = chunk[0];
        const uint32_t fr  = sd_rd32(&chunk[1]);
        const uint16_t off = (uint16_t)(chunk[5] | ((uint16_t)chunk[6] << 8));
        const size_t   n   = len - SD_SYNC_CHUNK_HDR;

        if (off == 0) {                       // empieza una trama
            active = true; tag = t; frame = fr; filled = 0; rank = sd_rd32(&chunk[7]);
        } else if (!active || t != tag || fr != frame || off != filled) {
            active = false;                   // fragmento suelto: lo acumulado ya no sirve
            return DISCARDED;
        }
        if ((size_t)off + n > SD_FRAME_SIZE) { active = false; return DISCARDED; }
        memcpy(&buf[off], &chunk[SD_SYNC_CHUNK_HDR], n);
        filled = (uint16_t)(off + n);
        if (filled < SD_FRAME_SIZE) return PARTIAL;
        active = false;
        return sd_frame_ok(buf) ? COMPLETE : BAD_CRC;
    }
};

// ------------------------------------------------------------
//  Control del pedido: qué pedir al Holter y cuándo. Lo que pide el
//  navegador (target) se cruza con lo que el Holter tiene (info de
//  Slow_Telemetry). Un solo pedido en vuelo; el siguiente sale al
//  terminar el anterior, o desde la primera trama faltante si se trabó.
// ------------------------------------------------------------
struct SyncRequest {
    uint32_t session;
    uint8_t  file;
    uint32_t start;    // trama (en orden) o rango del índice prioritario
    uint16_t count;
    uint8_t  tag;
    bool     prio;
};

static inline void sync_request_encode(const SyncRequest& r, uint8_t out[SD_SYNC_REQ_LEN]) {
    out[0] = r.prio ? 0x02 : 0x01;
    sd_wr32(&out[1], r.session);
    out[5] = r.file;
    sd_wr32(&out[6], r.start);
    out[10] = (uint8_t)(r.count & 0xFF);
    out[11] = (uint8_t)(r.count >> 8);
    out[12] = r.tag;
}

struct SyncCtl {
    // Lo que pidió el navegador.
    bool     target = false;
    uint32_t t_session = 0;
    uint8_t  t_file = 0;
    uint32_t next = 0;               // próxima trama EN ORDEN a entregar al navegador
    uint32_t pnext = 0;              // próximo RANGO prioritario a entregar
    // Lo que tiene el Holter (Slow_Telemetry).
    bool     h_known = false;
    uint32_t h_session = 0;
    uint8_t  h_file = 0;
    uint32_t h_frames = 0;
    uint32_t h_prio = 0;             // tramas en el índice prioritario del Holter
    // Pedido en vuelo.
    bool     inflight = false;
    bool     inflight_prio = false;
    uint8_t  tag = 0;
    uint32_t req_end = 0;
    uint32_t last_progress_ms = 0;
    uint32_t delivered = 0;          // tramas entregadas (estadística)

    void set_target(uint32_t session, uint8_t file, uint32_t from, uint32_t prio_from) {
        target = (session != 0);
        t_session = session;
        t_file = file;
        next = from;
        pnext = prio_from;
        inflight = false;            // lo que quede en vuelo trae la etiqueta vieja y se descarta
        tag++;
    }

    void on_holter_info(bool known, uint32_t session, uint8_t file, uint32_t frames, uint32_t prio) {
        h_known = known && session != 0;
        h_session = session;
        h_file = file;
        h_frames = frames;
        h_prio = prio;
    }

    bool matches() const {
        return target && h_known && t_session == h_session && t_file == h_file;
    }

    // Tramas prioritarias / en orden que el Holter tiene y el navegador todavía no.
    uint32_t backlog_prio() const { return (matches() && h_prio > pnext) ? (h_prio - pnext) : 0; }
    uint32_t backlog() const { return (matches() && h_frames > next) ? (h_frames - next) : 0; }

    // true y llena `r` si corresponde mandar un pedido ahora. Lo prioritario siempre primero.
    bool poll(uint32_t now_ms, bool link_ok, unsigned ws_clients, unsigned queue_free, SyncRequest& r) {
        if (!link_ok || ws_clients == 0 || (backlog_prio() == 0 && backlog() == 0)) {
            inflight = false;
            return false;
        }
        if (inflight && (uint32_t)(now_ms - last_progress_ms) < SYNC_STALL_MS) return false;
        if (queue_free < SYNC_BATCH_FRAMES) return false;   // el navegador todavía no se lleva lo anterior

        const bool prio = backlog_prio() > 0;
        const uint32_t pending = prio ? backlog_prio() : backlog();
        const uint32_t n = pending < SYNC_BATCH_FRAMES ? pending : SYNC_BATCH_FRAMES;
        const uint32_t start = prio ? pnext : next;
        r.session = t_session;
        r.file = t_file;
        r.start = start;
        r.count = (uint16_t)n;
        r.tag = ++tag;
        r.prio = prio;
        inflight = true;
        inflight_prio = prio;
        req_end = start + n;
        last_progress_ms = now_ms;
        return true;
    }

    // Trama completa y válida recibida. true = es la que sigue y debe entregarse.
    bool accept(uint8_t frame_tag, uint32_t frame, uint32_t rank, uint32_t now_ms) {
        if (!inflight || frame_tag != tag) return false;
        uint32_t& cur = inflight_prio ? pnext : next;
        const uint32_t pos = inflight_prio ? rank : frame;
        if (pos != cur) {
            // Del pedido vigente pero no la que sigue: se perdió una (CRC o cola llena). Se vuelve a pedir
            // ya desde la primera faltante, sin esperar SYNC_STALL_MS (el Holter reemplaza el pedido anterior).
            if (pos != SD_SYNC_RANK_NONE && pos > cur) inflight = false;
            return false;
        }
        cur++;
        delivered++;
        last_progress_ms = now_ms;
        if (cur >= req_end) inflight = false;
        return true;
    }

    // El pedido fue rechazado por el Holter (ATT) o no se pudo escribir.
    void on_request_failed(uint32_t now_ms) {
        inflight = true;                 // espera SYNC_STALL_MS antes de reintentar
        last_progress_ms = now_ms;
    }
};
