#!/usr/bin/env python3
"""
verify_session.py - Paso 16 (verificacion integrada): evalua un archivo de sesion del Holter (YYMMDDnn.BIN)
contra los criterios de VT-17 (24 h con 40 ciclos de presion) y deja los datos de consumo para VT-09.

Solo lee lo que el firmware registro en la SD (usa read_holter.py). NO reemplaza el ensayo: la sesion tiene que
haberse grabado de verdad, con el equipo completo, SD y presion activas, durante >= 24 h.

Uso:
    python verify_session.py 26101701.BIN
    python verify_session.py 26101701.BIN --min-valid-ratio 0.70 --min-day 20 --min-night 7 --autonomy-h 28.8

Criterios (todos ajustables por parametro):
    integridad  : sin tramas danadas, sin errores de escritura, sin bloques ni eventos perdidos, cierre presente
    duracion    : sesion >= --min-duration-h (24 h por defecto)
    ciclos      : de los 40 slots/dia (32 diurnos 07:00-22:30 cada 30 min, 8 nocturnos 23:00-06:00 cada 60 min),
                  proporcion de ciclos VALIDOS >= --min-valid-ratio, con >= --min-day diurnos y >= --min-night
                  nocturnos validos. La medicion de arranque y los reintentos no cuentan como slot.
    autonomia   : tiempo hasta el apagado seguro (6,0 V) >= --autonomy-h. Si la sesion termino por bateria se mide
                  directo; si no, se EXTRAPOLA la tension (solo orientativo: la curva del litio es casi plana).
Sale con codigo 0 si todos los criterios evaluables pasan, 1 si alguno falla, 2 si no se pudo leer la sesion.
"""
import argparse
import datetime
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import read_holter as rh  # noqa: E402

DAY_START_MIN = 7 * 60        # 07:00
NIGHT_START_MIN = 23 * 60     # 23:00
EVT_CYCLE_START, EVT_CYCLE_END, EVT_SKIP, EVT_BATT = 11, 12, 13, 14
RUN_STARTUP, RUN_SLOT, RUN_RETRY = 1, 2, 3
OUT_OMITTED, OUT_ABORTED, OUT_INVALID, OUT_VALID = 0, 1, 2, 3
SHUTDOWN_V = 6.0


def minute_of_day(t):
    d = datetime.datetime.fromtimestamp(t, datetime.timezone.utc)
    return d.hour * 60 + d.minute


def is_night(t):
    m = minute_of_day(t)
    return m >= NIGHT_START_MIN or m < DAY_START_MIN


def collect_cycles(events):
    """Empareja cada inicio de ciclo (tipo 11) con su fin (tipo 12). Devuelve lista de dicts."""
    cycles, open_c = [], None
    for et, kind, code, v in sorted(events, key=lambda e: e[0]):
        if kind == EVT_CYCLE_START:
            if open_c is not None:       # el anterior no llego a cerrarse (corte de energia)
                open_c["outcome"] = None
                cycles.append(open_c)
            open_c = {"t": et, "run": code, "target": v[0] / 10.0, "pack_v": v[1] / 100.0, "outcome": None}
        elif kind == EVT_CYCLE_END and open_c is not None:
            open_c["outcome"] = code
            open_c["dur_s"] = None if v[0] == rh.NAN16 else v[0] / 10.0
            cycles.append(open_c)
            open_c = None
    if open_c is not None:
        cycles.append(open_c)
    return cycles


def battery_points(events, t0):
    pts = []
    for et, kind, code, v in events:
        if kind == EVT_BATT and v[0] not in (0, rh.NAN16):
            pts.append(((et - t0) / 3600.0, v[0] / 100.0, v[1]))
    return sorted(pts)


def extrapolate_autonomy(pts):
    """Recta V(t) sobre el ultimo tercio de las lecturas; devuelve horas hasta SHUTDOWN_V (o None)."""
    if len(pts) < 6:
        return None
    seg = pts[-max(6, len(pts) // 3):]
    n = len(seg)
    mx = sum(p[0] for p in seg) / n
    my = sum(p[1] for p in seg) / n
    den = sum((p[0] - mx) ** 2 for p in seg)
    if den == 0:
        return None
    slope = sum((p[0] - mx) * (p[1] - my) for p in seg) / den   # V por hora
    if slope >= -1e-4:           # no se ve descarga: no se puede extrapolar
        return None
    return mx + (SHUTDOWN_V - my) / slope


def verdict(ok):
    return "PASA " if ok else "FALLA"


def main():
    ap = argparse.ArgumentParser(description="Verificacion integrada (VT-17 / VT-09) sobre una sesion del Holter")
    ap.add_argument("archivo")
    ap.add_argument("--min-duration-h", type=float, default=24.0)
    ap.add_argument("--min-valid-ratio", type=float, default=0.70)
    ap.add_argument("--expected-slots", type=int, default=40)
    ap.add_argument("--min-day", type=int, default=20)
    ap.add_argument("--min-night", type=int, default=7)
    ap.add_argument("--autonomy-h", type=float, default=28.8)
    a = ap.parse_args()

    try:
        res = rh.read_file(a.archivo)
    except OSError as e:
        print("No se pudo leer %s: %s" % (a.archivo, e))
        return 2
    h, c, ev = res["header"], res["close"], res["events"]
    if h is None or res["frames"] == 0:
        print("La sesion no tiene encabezado valido: no hay nada que verificar.")
        return 2

    results = []   # (nombre, ok|None, detalle)
    t0 = h["start_epoch"]
    t_end = c["end"] if c else (max([e[0] for e in ev] + [t0]))
    dur_h = (t_end - t0) / 3600.0

    # ---- integridad ----
    probs = []
    if res["bad"]:
        probs.append("%d tramas danadas" % res["bad"])
    if res["extra_bytes"]:
        probs.append("%d bytes sobrantes" % res["extra_bytes"])
    if res["headers"] > 1:
        probs.append("%d encabezados (la SD se reinicio)" % res["headers"])
    if c is None:
        probs.append("sin trama de cierre (reinicio o corte de energia)")
    else:
        for k, lbl in (("write_errors", "errores de escritura"), ("dropped_blocks", "bloques perdidos"),
                       ("dropped_events", "eventos perdidos"), ("saadc_hw_timeouts", "esperas agotadas del SAADC")):
            if c[k]:
                probs.append("%d %s" % (c[k], lbl))
    results.append(("Integridad de la sesion", not probs, "; ".join(probs) if probs else "sin tramas danadas ni perdidas"))

    # ---- duracion ----
    results.append(("Duracion >= %.1f h" % a.min_duration_h, dur_h >= a.min_duration_h, "%.2f h" % dur_h))

    # ---- ciclos de presion ----
    cycles = collect_cycles(ev)
    slots = [x for x in cycles if x["run"] == RUN_SLOT]
    startup = [x for x in cycles if x["run"] == RUN_STARTUP]
    retries = [x for x in cycles if x["run"] == RUN_RETRY]
    omitted = sum(1 for e in ev if e[1] == EVT_SKIP)

    def tally(night):
        sel = [x for x in slots if is_night(x["t"]) == night]
        return (sum(1 for x in sel if x["outcome"] == OUT_VALID), len(sel),
                sum(1 for x in sel if x["outcome"] == OUT_ABORTED),
                sum(1 for x in sel if x["outcome"] == OUT_INVALID))
    vd, td, ad, id_ = tally(False)
    vn, tn, an, in_ = tally(True)
    valid = vd + vn
    ratio = valid / float(a.expected_slots)
    print("Ciclos de presion (slots): %d ejecutados, %d omitidos por guarda; arranque %d; reintentos %d" % (
        len(slots), omitted, len(startup), len(retries)))
    print("  diurnos : %2d validos / %2d  (abortados %d, invalidos %d)" % (vd, td, ad, id_))
    print("  nocturnos: %2d validos / %2d  (abortados %d, invalidos %d)" % (vn, tn, an, in_))
    if c:
        cv, ct = c["prs_valid_day"] + c["prs_valid_night"], c["prs_total_day"] + c["prs_total_night"]
        print("  contadores del cierre: %d validos / %d totales (dia %d/%d, noche %d/%d)" % (
            cv, ct, c["prs_valid_day"], c["prs_total_day"], c["prs_valid_night"], c["prs_total_night"]))
        print("  (los contadores del cierre pueden incluir reintentos; no tienen que coincidir exacto con el conteo por slots)")
    results.append(("Ciclos validos >= %.0f %% de %d slots" % (100 * a.min_valid_ratio, a.expected_slots),
                    ratio >= a.min_valid_ratio, "%d/%d = %.1f %%" % (valid, a.expected_slots, 100 * ratio)))
    results.append(("Ciclos diurnos validos >= %d" % a.min_day, vd >= a.min_day, str(vd)))
    results.append(("Ciclos nocturnos validos >= %d" % a.min_night, vn >= a.min_night, str(vn)))

    # ---- bateria / autonomia (VT-17) y perfil para VT-09 ----
    pts = battery_points(ev, t0)
    if pts:
        print("Bateria: %d lecturas; primera %.2f V (%d %%), ultima %.2f V (%d %%)%s" % (
            len(pts), pts[0][1], pts[0][2], pts[-1][1], pts[-1][2],
            "; minima del pack %.3f V" % c["min_pack_v"] if c and c["min_pack_v"] is not None else ""))
    if c and c["reason"] == 1:
        results.append(("Autonomia >= %.1f h (medida: apagado seguro)" % a.autonomy_h, dur_h >= a.autonomy_h,
                        "%.2f h hasta el apagado seguro" % dur_h))
    else:
        est = extrapolate_autonomy(pts)
        if est is None:
            results.append(("Autonomia >= %.1f h" % a.autonomy_h, None,
                            "NO EVALUABLE: la sesion no llego al apagado seguro y no hay descarga medible. "
                            "Repetir el ensayo hasta el corte de 6,0 V"))
        else:
            results.append(("Autonomia >= %.1f h" % a.autonomy_h, None,
                            "NO EVALUABLE: solo EXTRAPOLADA (~%.1f h a %.1f V, orientativa). Repetir hasta el corte de 6,0 V" % (
                                est, SHUTDOWN_V)))
    mins = [x["pack_v"] for x in cycles if x["pack_v"]]
    if mins:
        print("Tension del pack al iniciar cada ciclo: minima %.2f V, maxima %.2f V (guarda de ciclo: ver NIBP_MIN_PACK_V)" % (
            min(mins), max(mins)))
    durs = [x["dur_s"] for x in cycles if x.get("dur_s") is not None and x["outcome"] in (OUT_VALID, OUT_INVALID)]
    if durs:
        print("Duracion de ciclo (VT-09, para recalcular la Tabla XXXIV con energy_budget.py): media %.1f s, maxima %.1f s" % (
            sum(durs) / len(durs), max(durs)))

    print()
    width = max(len(r[0]) for r in results)
    for name, ok, det in results:
        print("%s  %-*s  %s" % ("N/E  " if ok is None else verdict(ok), width, name, det))
    failed = [r for r in results if r[1] is False]
    ne = [r for r in results if r[1] is None]
    print()
    if failed:
        print("RESULTADO: FALLA (%d criterio(s))." % len(failed))
        return 1
    if ne:
        print("RESULTADO: sin fallas, pero %d criterio(s) no evaluable(s): la verificacion NO esta completa." % len(ne))
        return 0
    print("RESULTADO: PASA todos los criterios medidos en esta sesion.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
