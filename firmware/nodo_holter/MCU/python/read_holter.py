#!/usr/bin/env python3
"""
read_holter.py - Lee un archivo de sesion del Holter (YYMMDDnn.BIN, formato v2-v4 de sd_format.h).

Valida cada trama de 512 B (sincronia y CRC-16/CCITT-FALSE), muestra el encabezado, cuenta huecos y
tramas danadas, y puede exportar el ECG crudo a CSV. Solo usa la biblioteca estandar.

Uso:
    python read_holter.py 26101401.BIN
    python read_holter.py 26101401.BIN --csv ecg.csv     # idx, segundos, codigo ADC, mV en el pin del ADC
    python read_holter.py 26101401.BIN --events          # lista el catalogo de eventos (alarmas, NIBP, fallas, metricas...)

Formato (todo little-endian), una trama = 512 B:
    0 sync 0xA5 | 1 tipo<<4|banderas | 2..5 t_unix | 6..9 idx | 10..509 payload | 510..511 CRC
    tipos: 1 encabezado, 2 ECG (250 x u16, 0xFFFF = sin dato), 3 presion, 4 eventos, 5 cierre, 6 IMU (reservado)
    banderas: 1 estabilizando, 2 hora invalida, 4 hueco previo, 8 electrodo suelto
"""
import argparse
import datetime
import struct
import sys

FRAME = 512
SYNC = 0xA5
T_HEADER, T_ECG, T_PRS, T_EVT, T_CLOSE, T_IMU = 1, 2, 3, 4, 5, 6
ECG_PER_FRAME = 250
NO_DATA = 0xFFFF
# Muestra de ECG (formato v4): bits 13..0 codigo ADC, bit 14 latido informado por el detector del Holter en esa
# muestra, bit 15 electrodo suelto en esa muestra. En v3 los bits 14-15 vienen en 0.
ECG_CODE_MASK = 0x3FFF
ECG_RMARK = 0x4000
ECG_LEADOFF = 0x8000
FLAG_NAMES = [(1, "estabilizando"), (2, "hora invalida"), (4, "hueco previo"), (8, "electrodo suelto")]
EVT_KIND = {1: "alarma", 2: "ACK", 3: "NIBP", 5: "reinicio", 6: "NIBP invalida", 7: "aborto", 8: "falla",
            9: "sensor", 10: "metricas", 11: "inicio ciclo", 12: "fin ciclo", 13: "ciclo omitido",
            14: "bateria", 15: "estado", 16: "SD", 17: "sesion", 18: "prueba"}
EST_STATUS = {1: "pocos latidos", 2: "sin pico", 3: "pocos puntos antes", 4: "pocos puntos despues",
              5: "sin cruce PAS", 6: "sin cruce PAD", 7: "orden PAD<PAM<PAS", 8: "presion de pulso"}
FAULTS = {1: "cero del sensor", 2: "sensor congelado", 3: "sensor saturado", 4: "saltos del sensor",
          5: "la presion no subio (sistema de actuacion)", 6: "fuga", 7: "valvula no libera", 8: "valvula no regula"}
SENSOR = {0: "cero sano", 1: "cero fuera de rango", 2: "congelado", 3: "saturado", 4: "saltos"}
ABORT = {1: "presion maxima SW", 2: "presion maxima HW", 3: "manga > 180 s", 4: "bomba", 5: "valvula (sellar)",
         6: "sin muestras SAADC", 7: "sensor", 8: "fuga", 9: "valvula no libera", 10: "valvula no regula"}
SD_STAGE = {0: "escritura", 1: "init de la tarjeta", 2: "montaje FAT", 3: "nombre de archivo", 4: "apertura", 5: "encabezado"}
PHASE = {0: "-", 1: "auto-cero", 2: "inflado", 3: "retencion", 4: "desinflado", 5: "vaciado"}
RUN = {1: "arranque", 2: "slot", 3: "reintento"}
OUTCOME = {0: "omitido", 1: "abortado", 2: "invalido", 3: "valido"}
SKIP = {1: "estado", 2: "lectura de bateria fallida", 3: "sin lectura de bateria", 4: "bateria baja",
        5: "cambio de estado", 6: "SAADC"}
SD_EVT = {1: "error de SD", 2: "reabierta tras error de escritura", 3: "recuperada", 4: "poco espacio"}
BATT = {0: "periodica", 1: "bajo demanda"}
NAN16 = -32768
# Codigos de alarma (app_config.h, seccion 6; espejo de Nodo/src/holter_protocol.h)
ALARMAS = {0x01: "taquicardia", 0x02: "bradicardia", 0x03: "PAS alta", 0x04: "PAD alta", 0x05: "hipotension (PAS baja)",
           0x06: "malestar informado por el paciente (boton)", 0x10: "electrodo desconectado", 0x11: "bateria baja",
           0x12: "mala calidad de senal", 0x13: "sobrepresion", 0x14: "falla de actuador",
           0x15: "perdida de comunicacion", 0x16: "manga presurizada > 180 s", 0x17: "falla de SD"}
TIME_SRC = {0: "sin hora", 1: "BLE + DS3231 verificado", 2: "BLE (DS3231 sin verificar)"}
STOP_REASON = {0: "parada normal", 1: "apagado seguro (bateria)"}


def crc16_ccitt(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def fmt_t(t):
    # t_unix es la hora LOCAL como si fuera UTC ("epoch ingenuo")
    try:
        return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S")
    except (OverflowError, OSError, ValueError):
        return "?"


def flags_str(f):
    s = [n for bit, n in FLAG_NAMES if f & bit]
    return ",".join(s) if s else "-"


def _x(v, k):
    return "--" if v == NAN16 else "%.2f" % (v / k)


def describe_event(kind, code, v):
    """Texto legible de un registro del catalogo de eventos (ver sd_format.h)."""
    a, b, c = v
    if kind == 1 or kind == 2:
        return "alarma 0x%02X %s" % (code, ALARMAS.get(code, "")) if code in ALARMAS else "alarma 0x%02X" % code
    if kind == 3:
        return "PAM/PAS/PAD = %.1f / %.1f / %.1f mmHg" % (a / 10.0, b / 10.0, c / 10.0)
    if kind == 5:
        return "reinicio por error de SD" if code == 1 else "reinicio (%d)" % code
    if kind == 6:
        return "lectura invalida (%s): %d entradas de envolvente, %d muestras perdidas, primer latido alto=%d" % (
            EST_STATUS.get(code, code), a, b, c)
    if kind == 7:
        return "aborto (%s) en %s, presion %s mmHg, %s s del inicio" % (
            ABORT.get(code, code), PHASE.get(a, a), _x(b, 10.0), _x(c, 10.0))
    if kind == 8:
        return "falla confirmada: %s, medido %s / %s / %s" % (FAULTS.get(code, code), _x(a, 100.0), _x(b, 100.0), _x(c, 100.0))
    if kind == 9:
        return "sensor: %s, medido %s, umbral %s" % (SENSOR.get(code, code), _x(a, 100.0), _x(b, 100.0))
    if kind == 10:
        if code == 0:
            return "metricas: inflado %s mmHg/s, fuga %s mmHg/s, vaciado %s s" % (_x(a, 100.0), _x(b, 100.0), _x(c, 10.0))
        return "metricas: desinflado %s mmHg/s, cero %s mmHg, pack %s V" % (_x(a, 100.0), _x(b, 100.0), _x(c, 100.0))
    if kind == 11:
        return "inicio de ciclo (%s): objetivo %s mmHg, pack %s V" % (RUN.get(code, code), _x(a, 10.0), _x(b, 100.0))
    if kind == 12:
        return "fin de ciclo (%s): %s s, desinflado medio %s mmHg/s, objetivo %s mmHg" % (
            OUTCOME.get(code, code), _x(a, 10.0), _x(b, 100.0), _x(c, 10.0))
    if kind == 13:
        return "ciclo omitido (%s): pack %s V, estado %d, rc %d" % (SKIP.get(code, code), _x(a, 100.0), b, c)
    if kind == 14:
        return "bateria (%s): %s V, %d %%" % (BATT.get(code, code), _x(a, 100.0), b)
    if kind == 15:
        return "estado %d -> %d" % (a, code)
    if kind == 16:
        if code == 1 and (a or b or c):
            # v = etapa del fallo de apertura (1 init, 2 mount, 3 nombre, 4 open, 5 encabezado; 0 = escritura), rc, intentos
            return "SD: %s (etapa %s, rc %d, intentos %d)" % (SD_EVT.get(code, code), SD_STAGE.get(a, a), b, c)
        return "SD: %s%s" % (SD_EVT.get(code, code), " (%d)" % a if code in (2, 4) else "")
    if kind == 17:
        if code == 1:
            cause = reset_cause_text(a, b)
            return "la sesion anterior fue interrumpida" + (" (%s)" % cause if cause else "")
        return "sesion (%d)" % code
    if kind == 18:
        # Solo el build de prueba (CONFIG_HOLTER_TEST, test_instr.c; PROTOCOLO_VALIDACION.md)
        if code == 0:
            return "prueba SD: latencia max %.1f ms, media %.1f ms, %d tramas (ventana 10 s)" % (a / 10.0, b / 10.0, c)
        if code == 1:
            return "prueba RAM: ocupada %d B, heap max %d B, menor pila libre %d B" % (a * 16, b, c)
        if code == 2:
            return "BUILD DE PRUEBA: presion cada %d s, instrumentacion v%d, RAM estatica %d B" % (a, b, c * 16)
        return "prueba (%d)" % code
    return "v = %s" % (v,)


# Causa de un reinicio del Holter (reset_diag.h): tipo y detalle.
RESET_KIND = {1: "corte de alimentacion (cable, conector o bateria)", 2: "pin RESET", 3: "watchdog",
              4: "error fatal del firmware", 5: "bloqueo de CPU (lockup)", 6: "reinicio por software", 7: "otro"}
RESET_FATAL_REASON = {0: "excepcion de CPU", 1: "IRQ espuria", 2: "desborde de pila", 3: "k_oops",
                      4: "assert / k_panic"}
RESET_THREAD = {0: "hilo desconocido", 1: "hilo ECG", 2: "hilo de presion", 3: "hilo SD", 4: "envio BLE",
                5: "pila BLE / sistema", 6: "otro hilo de la aplicacion", 7: "main / idle"}


def reset_cause_text(kind, detail):
    """Texto de la causa de reinicio; "" si no se conoce (firmware anterior: 0/0)."""
    if kind == 3:
        parts = [n for bit, n in ((1, "ECG"), (2, "presion"), (4, "SD")) if detail & bit]
        return "watchdog: " + (", ".join(parts) + " sin actividad" if parts else "sin hilo identificado")
    if kind == 4:
        return "error fatal: %s en %s" % (RESET_FATAL_REASON.get(detail >> 3, "razon %d" % (detail >> 3)),
                                          RESET_THREAD.get(detail & 7, "hilo %d" % (detail & 7)))
    return RESET_KIND.get(kind, "")


def parse_header(p):
    h = {}
    h["magic"] = p[0:6].decode("ascii", "replace")
    h["version"] = p[6]
    h["device_id"] = p[8:16].hex()
    h["session_id"], h["start_epoch"] = struct.unpack_from("<II", p, 16)
    h["time_source"] = p[24]
    h["fs_hz"] = struct.unpack_from("<H", p, 26)[0]
    h["adc_bits"] = p[28]
    h["channel_mask"] = p[29]
    h["uv_per_code_x1000"] = struct.unpack_from("<I", p, 30)[0]
    h["samples_per_frame"] = struct.unpack_from("<H", p, 34)[0]
    h["thr"] = struct.unpack_from("<6H", p, 36)
    h["fw"] = tuple(p[48:51])
    h["battery_pct"] = p[51]
    h["free_mb"] = struct.unpack_from("<I", p, 52)[0]
    h["prs_fs_hz"] = struct.unpack_from("<H", p, 56)[0]
    if h["version"] >= 3:
        # v3: calibracion de presion y archivo dentro de la sesion (sd_format.c)
        h["file_seq"] = p[58]
        h["prs_zero_mv"] = struct.unpack_from("<I", p, 60)[0] / 100.0
        h["prs_mv_per_mmhg"] = struct.unpack_from("<I", p, 64)[0] / 10000.0
        h["prs_ac_gain"] = struct.unpack_from("<H", p, 68)[0] / 100.0
        h["prs_hw_cut_mmhg"] = struct.unpack_from("<H", p, 70)[0] / 10.0
    return h


def read_file(path):
    with open(path, "rb") as f:
        data = f.read()
    res = {"header": None, "close": None, "ecg": {}, "ecg_flags": {}, "ecg_marks": {}, "prs": [], "events": [],
           "frames": 0, "bad": 0, "extra_bytes": len(data) % FRAME, "order_errors": 0,
           "headers": 0}
    last_ecg_idx = None
    for off in range(0, len(data) - FRAME + 1, FRAME):
        fr = data[off:off + FRAME]
        crc_ok = struct.unpack_from("<H", fr, 510)[0] == crc16_ccitt(fr[:510])
        if fr[0] != SYNC or not crc_ok:
            res["bad"] += 1
            continue
        res["frames"] += 1
        typ, flags = fr[1] >> 4, fr[1] & 0x0F
        t, idx = struct.unpack_from("<II", fr, 2)
        p = fr[10:510]
        if typ == T_HEADER:
            res["headers"] += 1
            if res["header"] is None:
                res["header"] = parse_header(p)
        elif typ == T_ECG:
            words = struct.unpack("<250H", p)
            res["ecg"][idx] = tuple(NO_DATA if w == NO_DATA else (w & ECG_CODE_MASK) for w in words)
            res["ecg_marks"][idx] = tuple((0, 0) if w == NO_DATA else
                                          (1 if w & ECG_LEADOFF else 0, 1 if w & ECG_RMARK else 0) for w in words)
            res["ecg_flags"][idx] = (flags, t)
            if last_ecg_idx is not None and idx <= last_ecg_idx:
                res["order_errors"] += 1
            last_ecg_idx = idx
        elif typ == T_PRS:
            n = struct.unpack_from("<H", p, 0)[0]
            vals = struct.unpack_from("<%dH" % (2 * n), p, 2)
            res["prs"].append((idx, t, vals[0::2], vals[1::2]))
        elif typ == T_EVT:
            n = p[0]
            for i in range(n):
                r = p[1 + i * 12: 13 + i * 12]
                et, kind, code, a, b, c = struct.unpack("<IBBhhh", r)
                res["events"].append((et, kind, code, (a, b, c)))
        elif typ == T_CLOSE:
            end, reason = struct.unpack_from("<IB", p, 0)
            total, frames, dropped, werr, maxlat = struct.unpack_from("<5I", p, 8)
            pv_d, pt_d, pv_n, pt_n, sk_g, sk_l, ab, rt = struct.unpack_from("<8H", p, 28)
            by_fault = struct.unpack_from("<9H", p, 44)
            safety = struct.unpack_from("<H", p, 62)[0]
            d_ecg, d_prs, d_evt = struct.unpack_from("<3I", p, 64)
            min_mv, saadc_to = struct.unpack_from("<2H", p, 76)
            res["close"] = dict(end=end, reason=reason, total_samples=total, frames=frames,
                                dropped_blocks=dropped, write_errors=werr, max_latency_ms=maxlat,
                                prs_valid_day=pv_d, prs_total_day=pt_d, prs_valid_night=pv_n,
                                prs_total_night=pt_n, skipped_guard=sk_g, skipped_late=sk_l, aborted=ab,
                                retries=rt, by_fault=by_fault, safety_aborts=safety, dropped_ecg=d_ecg,
                                dropped_prs=d_prs, dropped_events=d_evt,
                                min_pack_v=None if min_mv == 0xFFFF else min_mv / 1000.0,
                                saadc_hw_timeouts=saadc_to)
    return res


def summarize(res, show_events):
    h = res["header"]
    if h is None:
        print("ATENCION: no hay trama de encabezado valida")
    else:
        mb = "desconocido" if h["free_mb"] == 0xFFFFFFFF else "%d MB" % h["free_mb"]
        print("Encabezado: %s v%d  firmware %d.%d.%d  dispositivo %s" % (
            h["magic"], h["version"], *h["fw"], h["device_id"]))
        print("  sesion %d, inicio %s (%s)" % (h["session_id"], fmt_t(h["start_epoch"]),
                                              TIME_SRC.get(h["time_source"], "?")))
        print("  ECG %d Hz, %d bits, %.3f uV por codigo en el pin del ADC, %d muestras por trama" % (
            h["fs_hz"], h["adc_bits"], h["uv_per_code_x1000"] / 1000.0, h["samples_per_frame"]))
        t = h["thr"]
        print("  umbrales: taquicardia %d, bradicardia %d, PAS alta %d, PAD alta %d, PAS baja %d, "
              "bateria %d%%" % t)
        print("  bateria al iniciar: %s, espacio libre: %s" % (
            "sin dato" if h["battery_pct"] == 0xFF else "%d%%" % h["battery_pct"], mb))
        if h["version"] >= 3:
            print("  archivo %d de la sesion; presion: cero %.2f mV, %.4f mV/mmHg, ganancia AC %.1f, corte HW %.1f mmHg" % (
                h["file_seq"], h["prs_zero_mv"], h["prs_mv_per_mmhg"], h["prs_ac_gain"], h["prs_hw_cut_mmhg"]))
    print("Tramas validas: %d, danadas (se descartan): %d%s" % (
        res["frames"], res["bad"],
        ", bytes sobrantes: %d" % res["extra_bytes"] if res["extra_bytes"] else ""))
    if res["headers"] > 1:
        print("Encabezados: %d (la SD se reinicio y abrio otro archivo dentro de la misma sesion)" %
              res["headers"])
    idxs = sorted(res["ecg"])
    if idxs:
        n_frames = len(idxs)
        gaps = []
        for a, b in zip(idxs, idxs[1:]):
            if b != a + ECG_PER_FRAME:
                gaps.append((a + ECG_PER_FRAME, b))
        missing = sum((b - a) for a, b in gaps)
        nodata = sum(1 for k in idxs for s in res["ecg"][k] if s == NO_DATA)
        fs = h["fs_hz"] if h else 250
        total = n_frames * ECG_PER_FRAME
        print("ECG: %d tramas = %.1f s de registro (%d muestras), primera muestra idx=%d" % (
            n_frames, total / fs, total, idxs[0]))
        print("  tramas faltantes: %d huecos, %d muestras (%.1f s)" % (len(gaps), missing, missing / fs))
        for a, b in gaps[:10]:
            print("    falta idx %d..%d" % (a, b - 1))
        print("  muestras sin dato dentro de tramas: %d (%.1f s)" % (nodata, nodata / fs))
        if h and h["version"] >= 4:
            rm = sum(m[1] for k in idxs for m in res["ecg_marks"][k])
            lo = sum(m[0] for k in idxs for m in res["ecg_marks"][k])
            print("  latidos informados por el detector del Holter: %d; muestras con electrodo suelto: %d (%.1f s)" % (
                rm, lo, lo / fs))
        counts = {}
        for k in idxs:
            for bit, name in FLAG_NAMES:
                if res["ecg_flags"][k][0] & bit:
                    counts[name] = counts.get(name, 0) + 1
        if counts:
            print("  tramas con bandera: " + ", ".join("%s=%d" % kv for kv in sorted(counts.items())))
        if res["order_errors"]:
            print("  ATENCION: %d tramas de ECG fuera de orden" % res["order_errors"])
    if res["prs"]:
        print("Presion: %d tramas, %d muestras" % (len(res["prs"]), sum(len(p[2]) for p in res["prs"])))
        # El idx de presion va en unidades de 250 Hz (la misma base que el ECG, plan 4.5): las muestras de
        # 50 Hz distan 5. Cada corte de continuidad es un ciclo NIBP nuevo o una muestra perdida.
        step = 250 // max(res["header"]["prs_fs_hz"], 1) if res.get("header") and res["header"].get("prs_fs_hz") else 5
        segs = []
        for idx, t, dc, ac in sorted(res["prs"], key=lambda r: r[0]):
            n = len(dc)
            if segs and idx == segs[-1][1]:
                segs[-1][1] = idx + n * step
            else:
                segs.append([idx, idx + n * step])
        print("  %d segmentos continuos (ciclos o huecos):" % len(segs))
        for a, b in segs:
            print("    idx %d..%d  (t = %.1f s, %.1f s de duracion)" % (a, b - 1, a / 250.0, (b - a) / 250.0))
    print("Eventos: %d" % len(res["events"]))
    if show_events:
        for et, kind, code, v in res["events"]:
            print("  %s  %-13s %s" % (fmt_t(et), EVT_KIND.get(kind, str(kind)), describe_event(kind, code, v)))
    c = res["close"]
    if c is None:
        print("Cierre: NO HAY (la sesion termino por un reinicio o un corte de energia)")
    else:
        print("Cierre: %s, fin %s" % (STOP_REASON.get(c["reason"], c["reason"]), fmt_t(c["end"])))
        print("  muestras producidas %d, tramas escritas %d, errores de escritura %d, escritura mas lenta %d ms" % (
            c["total_samples"], c["frames"], c["write_errors"], c["max_latency_ms"]))
        print("  bloques perdidos: ECG %d, presion %d (total %d); eventos perdidos %d" % (
            c["dropped_ecg"], c["dropped_prs"], c["dropped_blocks"], c["dropped_events"]))
        print("  tension minima del pack: %s, esperas agotadas del SAADC: %d" % (
            "sin dato" if c["min_pack_v"] is None else "%.3f V" % c["min_pack_v"], c["saadc_hw_timeouts"]))
        tot = c["prs_total_day"] + c["prs_total_night"]
        if tot or c["aborted"] or c["skipped_guard"]:
            val = c["prs_valid_day"] + c["prs_valid_night"]
            print("  presion: validas %d/%d (%.0f %%): dia %d/%d, noche %d/%d; omitidas por guarda %d, por tiempo %d; "
                  "abortadas %d (de seguridad %d); reintentos %d" % (
                      val, tot, 100.0 * val / tot if tot else 0.0, c["prs_valid_day"], c["prs_total_day"],
                      c["prs_valid_night"], c["prs_total_night"], c["skipped_guard"], c["skipped_late"],
                      c["aborted"], c["safety_aborts"], c["retries"]))
            bf = [(FAULTS.get(i, str(i)), n) for i, n in enumerate(c["by_fault"]) if i and n]
            if bf:
                print("  abortos por falla del detector: " + ", ".join("%s=%d" % kv for kv in bf))


def export_csv(res, path):
    h = res["header"]
    fs = h["fs_hz"] if h else 250
    uv = (h["uv_per_code_x1000"] / 1000.0) if h else 219.727
    with open(path, "w") as f:
        f.write("idx,segundos,codigo,mV_pin_adc,electrodo_suelto,latido_holter\n")
        for k in sorted(res["ecg"]):
            marks = res["ecg_marks"].get(k)
            for i, s in enumerate(res["ecg"][k]):
                n = k + i
                if s == NO_DATA:
                    f.write("%d,%.4f,,,,\n" % (n, n / fs))
                else:
                    lo, rm = marks[i] if marks else (0, 0)
                    f.write("%d,%.4f,%d,%.4f,%d,%d\n" % (n, n / fs, s, s * uv / 1000.0, lo, rm))


def main():
    ap = argparse.ArgumentParser(description="Lector de archivos de sesion del Holter (formato v2-v4)")
    ap.add_argument("archivo")
    ap.add_argument("--csv", help="exporta el ECG crudo a este CSV")
    ap.add_argument("--events", action="store_true", help="lista los eventos")
    a = ap.parse_args()
    res = read_file(a.archivo)
    summarize(res, a.events)
    if a.csv:
        export_csv(res, a.csv)
        print("ECG exportado a", a.csv)
    return 0 if res["frames"] > 0 else 1


if __name__ == "__main__":
    sys.exit(main())
