#pragma once
#include <stdint.h>

// ============================================================
//  Envío del WebSocket cliente por cliente (lógica PURA; test/host la prueba).
//
//  Task_WS_Broadcaster decide cliente por cliente, para que uno que deja de leer (pestaña congelada por
//  el navegador, teléfono con la pantalla apagada, socket que nunca avisó su cierre) no deje SIN
//  telemetría a los demás. Por cliente y por ciclo:
//    - cola con lugar          -> SEND (o SEND_GAP si perdió mensajes: su ECG se corta en vez de unirse mal)
//    - cola llena              -> SKIP y cuenta el ciclo
//    - llena WS_STALL_CYCLES   -> CLOSE: se cierra ese cliente (el dashboard se reconecta solo al volver)
//  Si TODOS los clientes están llenos se salta el ciclo sin vaciar el ECG (all_full), para que una red
//  lenta compartida no pierda señal.
// ============================================================

#define WS_FANOUT_SLOTS   8
#define WS_STALL_CYCLES   25     // 25 ciclos de 200 ms = 5 s sin poder escribirle

struct WsFanout {
    enum Act : uint8_t { NONE = 0, SEND, SEND_GAP, SKIP, CLOSE };

    uint32_t id[WS_FANOUT_SLOTS]     = {0};   // 0 = libre (AsyncWebSocket numera desde 1)
    uint8_t  stall[WS_FANOUT_SLOTS]  = {0};
    bool     missed[WS_FANOUT_SLOTS] = {false};

    void add(uint32_t cid) {
        int freeSlot = -1;
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            if (id[i] == cid) return;
            if (id[i] == 0 && freeSlot < 0) freeSlot = i;
        }
        if (freeSlot < 0) freeSlot = 0;   // no debería pasar (WS_MAX_CLIENTS < slots): se reutiliza el primero
        id[freeSlot] = cid; stall[freeSlot] = 0; missed[freeSlot] = false;
    }
    void remove(uint32_t cid) {
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            if (id[i] == cid) { id[i] = 0; stall[i] = 0; missed[i] = false; }
        }
    }

    // present[i]: el cliente del slot i sigue conectado; full[i]: su cola está llena.
    // Llena act[i]. Devuelve true si TODOS los presentes están llenos (no vaciar el ECG este ciclo).
    bool plan(const bool present[WS_FANOUT_SLOTS], const bool full[WS_FANOUT_SLOTS], Act act[WS_FANOUT_SLOTS]) {
        int nPresent = 0, nFull = 0;
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            if (id[i] != 0 && present[i]) { nPresent++; if (full[i]) nFull++; }
        }
        const bool allFull = (nPresent > 0 && nFull == nPresent);
        for (int i = 0; i < WS_FANOUT_SLOTS; i++) {
            act[i] = NONE;
            if (id[i] == 0 || !present[i]) continue;
            if (!full[i]) {
                act[i] = missed[i] ? SEND_GAP : SEND;
                missed[i] = false;
                stall[i] = 0;
                continue;
            }
            if (stall[i] < 255) stall[i]++;
            if (stall[i] >= WS_STALL_CYCLES) {
                act[i] = CLOSE;
                stall[i] = 0;
            } else {
                act[i] = SKIP;
            }
            // Con el ECG sin vaciar (todos llenos) nada se pierde; si los demás sí recibieron, éste perdió un lote.
            if (!allFull) missed[i] = true;
        }
        return allFull;
    }
};
