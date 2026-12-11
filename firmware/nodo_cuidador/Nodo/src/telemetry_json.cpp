#include "telemetry_json.h"
#include "ecg_gap.h"

#include <ArduinoJson.h>
#include <math.h>

void ecg_batch_drain(EcgBatch& batch) {
    static uint32_t s_lastSeq = 0;        // seq del Nodo del último paquete entregado
    static bool     s_haveMcuSeq = false; // hubo un paquete previo con contador del Holter
    static uint16_t s_lastMcuSeq = 0;

    batch.count = 0;
    batch.gap   = false;
    batch.nseq  = 0;

    EcgPacket pkt;
    for (int i = 0; i < ECG_BATCH_MAX_PACKETS; i++) {
        if (xQueueReceive(g_ecgQueue, &pkt, 0) != pdTRUE) break;

        // Hueco por descarte en el Nodo (cola llena o vaciada)...
        if (ecg_node_seq_gap(s_lastSeq, pkt.seq)) {
            batch.gap = true;
        }
        s_lastSeq = pkt.seq;
        // ...o por pérdida antes de llegar (Holter o aire), que solo ve el contador del Holter.
        if (pkt.has_mcu_seq) {
            if (ecg_mcu_seq_gap(s_haveMcuSeq, s_lastMcuSeq, pkt.mcu_seq)) {
                batch.gap = true;
            }
            s_haveMcuSeq = true;
            s_lastMcuSeq = pkt.mcu_seq;
            if (batch.nseq < ECG_BATCH_MAX_PACKETS) batch.seqs[batch.nseq++] = pkt.mcu_seq;
        } else {
            s_haveMcuSeq = false;   // paquete sin contador: no se puede encadenar con el siguiente
        }

        memcpy(&batch.samples[batch.count], pkt.samples, pkt.count * sizeof(uint16_t));
        batch.count += pkt.count;
    }
}

String telemetry_to_json(const Telemetry& t, const EcgBatch& ecg, uint32_t nowMs, const SyncStatus* sync, bool withSeqs) {
    JsonDocument doc;

    const bool fresh = t.connected && t.slow_valid &&
                       (uint32_t)(nowMs - t.last_slow_rx_ms) <= HEARTBEAT_TIMEOUT_MS;

    doc["connected"] = t.connected;
    doc["valid"]     = fresh;

    // Flags de estado del Holter (null si no hay telemetría vigente o el
    // Holter no los envía).
    const bool flags = fresh && t.flags_known;
    if (flags) {
        doc["session"]     = (t.status_flags & SF_SESSION)     != 0;
        doc["time_prog"]   = (t.status_flags & SF_TIME_PROG)   != 0;
        doc["sd"]          = (t.status_flags & SF_SD_REC)      != 0;
        doc["sd_err"]      = (t.status_flags & SF_SD_ERROR)    != 0;
        doc["settling"]    = (t.status_flags & SF_SETTLING)    != 0;
        doc["interrupted"] = (t.status_flags & SF_INTERRUPTED) != 0;
        doc["nibp_measuring"]  = (t.status_flags & SF_NIBP_MEASURING)  != 0;
        doc["nibp_last_valid"] = (t.status_flags & SF_NIBP_LAST_VALID) != 0;
    } else {
        doc["session"]     = nullptr;
        doc["time_prog"]   = nullptr;
        doc["sd"]          = nullptr;
        doc["sd_err"]      = nullptr;
        doc["settling"]    = nullptr;
        doc["interrupted"] = nullptr;
        doc["nibp_measuring"]  = nullptr;
        doc["nibp_last_valid"] = nullptr;
    }

    // Con el Holter en reposo (VCC cortado) no hay ninguna medición: electrodo,
    // bomba, válvula y falla irían en 0 y el dashboard mostraría "electrodo OK"
    // sin ECG. Se publican como null.
    const bool measuring = fresh && !(flags && !(t.status_flags & SF_SESSION));

    if (measuring) {
        doc["electrode"] = t.electrode_status;
        doc["pump"]      = t.pump_status;
        doc["valve"]     = t.valve_status;
        doc["fault"]     = t.fault_flags;
    } else {
        doc["electrode"] = nullptr;
        doc["pump"]      = nullptr;
        doc["valve"]     = nullptr;
        doc["fault"]     = nullptr;
    }

    // Batería: 0xFF = sin dato (reposo).
    if (fresh && t.battery_pct != BATTERY_NO_DATA) doc["battery"] = t.battery_pct;
    else                                           doc["battery"] = nullptr;

    // FC 0 = el Holter no tiene medición vigente: null para que el dashboard
    // muestre "--" y no "0 lpm".
    if (measuring && t.heart_rate != 0) doc["hr"] = t.heart_rate;
    else                                doc["hr"] = nullptr;

    // Un NaN o infinito se publica como null de forma explícita (ArduinoJson
    // ya lo haría, pero no hay que depender de eso).
    if (measuring && isfinite(t.sbp)) doc["sbp"] = t.sbp; else doc["sbp"] = nullptr;
    if (measuring && isfinite(t.dbp)) doc["dbp"] = t.dbp; else doc["dbp"] = nullptr;
    if (measuring && isfinite(t.map)) doc["map"] = t.map; else doc["map"] = nullptr;

    JsonArray samples = doc["ecg"].to<JsonArray>();
    for (size_t i = 0; i < ecg.count; i++) {
        samples.add(ecg.samples[i]);
    }
    doc["ecg_gap"] = ecg.gap;

    // Resultados de comandos GATT: los últimos CMD_RESULT_RING_LEN que aún no
    // caducaron (ver shared_state.h), en orden de seq ascendente.
    doc["cmd_seq"] = t.cmd_seq;
    JsonArray cmds = doc["cmds"].to<JsonArray>();
    uint32_t first = (t.cmd_seq > CMD_RESULT_RING_LEN) ? (t.cmd_seq - CMD_RESULT_RING_LEN + 1) : 1;
    for (uint32_t s = first; s <= t.cmd_seq; s++) {
        const CmdResult& r = t.cmd_ring[s % CMD_RESULT_RING_LEN];
        if (r.seq != s || (uint32_t)(nowMs - r.ms) > CMD_RESULT_TTL_MS) continue;
        JsonObject o = cmds.add<JsonObject>();
        o["seq"]    = r.seq;
        o["type"]   = r.type;
        o["ok"]     = r.ok;
        o["reason"] = r.reason;
    }

    JsonArray alarms = doc["alarms"].to<JsonArray>();
    for (uint8_t i = 0; i < t.active_alarm_count; i++) {
        alarms.add(t.active_alarms[i]);
    }

    // Histórico de la SD: lo que el Holter tiene (con telemetría vigente) y el
    // estado del retransmisor. Sin sesión de archivo legible va null.
    if (fresh && t.sd_known && t.sd_session != 0) {
        doc["sd_session"] = t.sd_session;
        doc["sd_file"]    = t.sd_file;
        doc["sd_frames"]  = t.sd_frames;
        if (t.sd_prio_known) {
            doc["sd_prio"]      = t.sd_prio;
            doc["sd_prio_over"] = t.sd_prio_over;
        } else {
            doc["sd_prio"]      = nullptr;
            doc["sd_prio_over"] = nullptr;
        }
    } else {
        doc["sd_session"] = nullptr;
        doc["sd_file"]    = nullptr;
        doc["sd_frames"]  = nullptr;
        doc["sd_prio"]    = nullptr;
        doc["sd_prio_over"] = nullptr;
    }
    if (fresh && t.sd_erase_known) {
        static const char* const kEraseState[] = { "idle", "running", "ok", "fail" };
        JsonObject e = doc["sd_erase"].to<JsonObject>();
        e["state"] = (t.sd_erase_state <= SD_ERASE_FAIL) ? kEraseState[t.sd_erase_state] : "fail";
        e["files"] = t.sd_erase_files;
    } else {
        doc["sd_erase"] = nullptr;
    }
    // Enlace BLE: RSSI visto por el Nodo (dBm, null sin conexión) y caídas desde que arrancó el Nodo.
    if (t.connected && t.rssi_valid) doc["rssi"] = t.rssi_dbm;
    else                             doc["rssi"] = nullptr;
    doc["link_drops"] = t.link_drops;

    // Presión: resultado del último intento (null sin el dato) y segundos hasta la próxima medición.
    if (flags && t.nibp_res_known) {
        JsonObject n = doc["nibp_last"].to<JsonObject>();
        n["result"] = t.nibp_result;
        n["reason"] = t.nibp_reason;
        n["seq"]    = t.nibp_seq;
        if (t.nibp_next_s != 0xFFFF) doc["nibp_next_s"] = t.nibp_next_s; else doc["nibp_next_s"] = nullptr;
    } else {
        doc["nibp_last"]   = nullptr;
        doc["nibp_next_s"] = nullptr;
    }

    // Resultado del último inicio (null sin el dato): el dashboard reconoce un rechazo por batería crítica.
    if (fresh && t.start_known) {
        JsonObject s = doc["start"].to<JsonObject>();
        s["result"] = t.start_result;
        if (t.start_batt != BATTERY_NO_DATA) s["batt"] = t.start_batt; else s["batt"] = nullptr;
        s["seq"] = t.start_seq;
    } else {
        doc["start"] = nullptr;
    }

    // Causa del último reinicio del Holter (null si su firmware no la informa o no hay telemetría vigente).
    if (fresh && t.reset_known) {
        JsonObject r = doc["reset"].to<JsonObject>();
        r["kind"]   = t.reset_kind;
        r["detail"] = t.reset_detail;
    } else {
        doc["reset"] = nullptr;
    }

    if (sync != nullptr) {
        JsonObject o = doc["sync"].to<JsonObject>();
        o["target"]  = sync->target;
        o["session"] = sync->session;
        o["file"]    = sync->file;
        o["next"]    = sync->next;
        o["pnext"]   = sync->pnext;
        o["active"]  = sync->active;
        o["bps"]     = sync->bps;
    }

    // Modo prueba (test_mode.h): contador del Holter de cada paquete del lote, AL FINAL para que el resto del
    // JSON no cambie. El navegador de prueba (data/test_mode.js) lo usa para contar paquetes y medir latencia.
    if (withSeqs) {
        JsonArray q = doc["ecg_seqs"].to<JsonArray>();
        for (uint8_t i = 0; i < ecg.nseq; i++) q.add(ecg.seqs[i]);
    }

    String out;
    out.reserve(measureJson(doc));
    serializeJson(doc, out);
    return out;
}
