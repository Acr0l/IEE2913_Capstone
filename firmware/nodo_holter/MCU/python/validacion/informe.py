#!/usr/bin/env python3
"""informe.py - Corre toda la validacion cuantitativa de una sesion (PROTOCOLO_VALIDACION.md) y deja en --out:
    resumen.md                 UNA tabla con las cifras principales y los criterios
    0_cronograma.png ... 4_ble.png
    ecg_snr.csv, presion_ciclos.csv, sistema.csv, paquetes.csv   (los datos de cada grafico)

Uso:
    python informe.py --bin S.BIN --nodo logs/nodo.log --nav prueba_nav.csv --out resultados/
    python informe.py --bin S.BIN --out resultados/           (sin BLE: solo ECG, presion y sistema)

Requiere numpy, scipy y matplotlib. El .BIN debe ser del BUILD DE PRUEBA (holter_test.conf): si no, se detiene.
"""
import argparse
import csv
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ble  # noqa: E402
import ecg_snr  # noqa: E402
import graficos  # noqa: E402
import holter_bin  # noqa: E402
import presion  # noqa: E402
import sesion  # noqa: E402
import sistema  # noqa: E402


def _w(path, rows, cols):
    with open(path, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for r in rows:
            w.writerow([("" if (isinstance(r.get(c), float) and not np.isfinite(r.get(c))) else r.get(c)) for c in cols])


def f(v, nd=1):
    return "--" if v is None or (isinstance(v, float) and not np.isfinite(v)) else ("%.*f" % (nd, v)).replace(".", ",")


def run(bin_path, out, nodo=None, nav=None, allow_production=False):
    os.makedirs(out, exist_ok=True)
    sess = holter_bin.load(bin_path)
    no_marker = False
    try:
        period, ver, ram_static = holter_bin.require_test_build(sess)
    except holter_bin.NotTestBuild:
        # Sin la marca, pero con los eventos de RAM/SD del build de prueba: es una sesion de prueba cuya marca no
        # quedo grabada. Se analiza igual (con aviso) en vez de perder la sesion.
        has_test = bool(sess.events_of(holter_bin.EVT_TEST, holter_bin.TEST_SD) or
                        sess.events_of(holter_bin.EVT_TEST, holter_bin.TEST_RAM))
        if not (allow_production or has_test):
            raise
        no_marker = has_test
        period, ver, ram_static = None, None, 0
    if period is not None and period != sesion.TEST_PERIOD_S:
        print("AVISO: el .BIN trae un periodo de presion de %s s y el cronograma espera %d s: las mediciones no caen "
              "en las fases previstas (¿se flasheo el build de prueba correcto?)" % (period, sesion.TEST_PERIOD_S),
              file=sys.stderr)
    nibp = sesion.nibp_intervals(sess)
    R = {"bin": bin_path, "period": period, "instr": ver, "bad_frames": sess.bad_frames, "ecg_gaps": sess.ecg_gaps,
         "no_marker": no_marker}
    if no_marker:
        print("AVISO: el .BIN trae los eventos del build de prueba pero no su marca (evento 18 code 2): se analiza "
              "igual; la RAM reservada queda sin dato.", file=sys.stderr)

    # 1 ECG
    rows, _r = ecg_snr.analyze(sess)
    summ = ecg_snr.summarize(rows)
    _w(os.path.join(out, "ecg_snr.csv"), rows, ["cond", "t0", "t1", "presion", "M", "rr_s", "snr_db", "computable", "motivo"])
    graficos.fig_cronograma(os.path.join(out, "0_cronograma.png"))
    graficos.fig_ecg(os.path.join(out, "1_ecg_snr.png"), rows, summ, nibp)
    R["ecg"] = summ

    # 2 Presion
    cyc = presion.analyze(sess)
    prow = [c[0] for c in cyc]
    floor = presion.noise_floor(prow)
    _w(os.path.join(out, "presion_ciclos.csv"), prow, ["name", "cond", "t_start", "outcome", "r_mean", "e_r", "sigma_r",
                                                      "w_t0", "w_t1", "p_max", "sigma_dc_mmhg", "sigma_ac_codes",
                                                      "zero_code", "gaps", "motivo"])
    graficos.fig_presion(os.path.join(out, "2_presion.png"), cyc, floor)
    R["prs"] = prow
    R["floor"] = floor

    # 3 y 4 Sistema
    ssum, sser = sistema.analyze(sess, ram_static)
    _w(os.path.join(out, "sistema.csv"),
       [dict(t_s=t, l_sd_max_ms=m, frames=n) for t, m, n in zip(sser["sd_t"], sser["sd_max"], sser["sd_n"])] +
       [dict(t_s=t, ram_used_b=u) for t, u in zip(sser["ram_t"], sser["ram_used"])],
       ["t_s", "l_sd_max_ms", "frames", "ram_used_b"])
    graficos.fig_sistema(os.path.join(out, "3_sistema.png"), ssum, sser, nibp, sistema.L_CRIT_MS, sistema.L_DEADLINE_MS)
    R["sys"] = ssum

    # 5 BLE
    if nodo:
        bres, per = ble.analyze(nodo, nav, n_breaks=sess.ecg_gaps)
        pm = ble.per_minute(per)
        _w(os.path.join(out, "paquetes.csv"),
           [dict(seq=int(s), t_rel_s=t, L1_ms=a, L2_ms=b, Le2e_ms=c) for s, t, a, b, c in
            zip(per["seq"], per["t_rel_s"], per["L1"], per["L2"], per["Le2e"])],
           ["seq", "t_rel_s", "L1_ms", "L2_ms", "Le2e_ms"])
        graficos.fig_ble(os.path.join(out, "4_ble.png"), bres, pm, nibp)
        R["ble"] = bres

    with open(os.path.join(out, "resumen.md"), "w", encoding="utf-8") as fh:
        fh.write(resumen_md(R))
    return R


def resumen_md(R):
    L = ["# Validación cuantitativa — resumen", "",
         "Archivo: `%s` · build de prueba: periodo de presión %s s, instrumentación v%s · tramas dañadas: %d · "
         "cortes de continuidad del ECG: %d" % (os.path.basename(R["bin"]), R["period"], R["instr"], R["bad_frames"],
                                                 R["ecg_gaps"]), "",
         ""]
    if R["period"] is not None and R["period"] != sesion.TEST_PERIOD_S:
        L += ["**AVISO:** el .BIN trae un periodo de presión de %s s y el cronograma de la sesión espera %d s: las "
              "mediciones no caen en las fases previstas." % (R["period"], sesion.TEST_PERIOD_S), ""]
    if R.get("no_marker"):
        L += ["**AVISO:** el .BIN trae los eventos de RAM y SD del build de prueba, pero no su marca (evento 18 code 2). "
              "Se analizó igual; la RAM reservada queda sin dato.", ""]
    if R.get("ble", {}).get("serial_lost"):
        L += ["**AVISO:** el Nodo informó %d llegadas BLE que no alcanzó a escribir por serial (`#TEST,lost`): la "
              "entrega MCU→Nodo puede estar subestimada en hasta esa cantidad." % R["ble"]["serial_lost"], ""]
    L += ["| Prueba | Métrica | Resultado | Criterio |", "|---|---|---|---|"]
    for c in sesion.ECG_CONDITIONS:
        s = R["ecg"][c]
        sp, cp = s["sin_presion"], s["con_presion"]
        L.append("| ECG %s | SNR mediana (dB), todas las ventanas | **%s** (P25–P75 %s–%s; rango %s–%s; n = %d de %d; "
                 "no computables %s %%) · sin presión %s (n = %d) · con presión %s (n = %d) | descriptivo |"
                 % (c, f(s["median"]), f(s["p25"]), f(s["p75"]), f(s["min"]), f(s["max"]), s["n"], s["n_cand"],
                    f(s["no_comp_pct"], 0), f(sp["median"]), sp["n"], f(cp["median"]), cp["n"]))
    for r in R["prs"]:
        if r["motivo"]:
            L.append("| Presión %s (%s) | e_r, σ_r | %s | — |" % (r["name"], r["cond"], r["motivo"]))
        else:
            L.append("| Presión %s (%s) | e_r · σ_r (mmHg/s) | **%s** · %s (tasa media %s) | \\|e_r\\| ≤ 0,3 (propuesto) |"
                     % (r["name"], r["cond"], f(r["e_r"], 2), f(r["sigma_r"], 2), f(r["r_mean"], 2)))
    L.append("| Presión | ruido de piso σ_DC (P1) | **%s mmHg** | referencia de banco 0,17 mmHg |" % f(R["floor"], 2))
    s = R["sys"]
    L.append("| RAM | ocupada pico / reservada | **%s KB** (%s %% de 256 KB) / %s KB | — |"
             % (f(s["ram_peak_b"] / 1024), f(s["ram_peak_pct"], 0), f(s["ram_static_b"] / 1024)))
    L.append("| SD | L_SD máx (%d tramas) | **%s ms** (a los %s min; media %s ms) | ≤ 1200 ms: %s |"
             % (s["frames"], f(s["l_max_ms"]), f(s["l_max_t"] / 60 if np.isfinite(s["l_max_t"]) else np.nan),
                f(s["l_mean_ms"]), "cumple" if s["l_ok"] else "NO cumple"))
    L.append("| SD | bloques perdidos (cierre) | ECG %s · presión %s | 0 |" % (s["dropped_ecg"], s["dropped_prs"]))
    if "ble" in R:
        b = R["ble"]
        lo, hi = b["ci_nodo"]
        L.append("| BLE | entrega MCU→Nodo | **%s %%** (%d/%d; IC95 %s–%s) | — |"
                 % (f(100 * b["pdr_nodo"], 2), b["got_nodo"], b["n_gen"], f(100 * lo, 2), f(100 * hi, 2)))
        if "pdr_e2e" in b:
            lo, hi = b["ci_e2e"]
            L.append("| BLE | entrega extremo a extremo | **%s %%** (%d/%d; IC95 %s–%s) | — |"
                     % (f(100 * b["pdr_e2e"], 2), b["got_nav"], b["n_gen"], f(100 * lo, 2), f(100 * hi, 2)))
        L.append("| BLE | latencia MCU→Nodo (ms) | mediana **%s** · P99 %s · máx %s | sesgo ≤ L_mín (§7.3) |"
                 % (f(b["l1_median"]), f(b["l1_p99"]), f(b["l1_max"])))
        if "le_median" in b:
            L.append("| BLE | latencia Nodo→navegador (ms) | mediana **%s** · P99 %s · máx %s | ± %s ms (sincronía) |"
                     % (f(b["l2_median"]), f(b["l2_p99"]), f(b["l2_max"]), f(b["sync_unc_ms"])))
            L.append("| BLE | latencia extremo a extremo (ms) | mediana **%s** · P99 %s · máx %s | — |"
                     % (f(b["le_median"]), f(b["le_p99"]), f(b["le_max"])))
    L += ["", "Figuras: 0_cronograma.png, 1_ecg_snr.png, 2_presion.png, 3_sistema.png%s." %
          (", 4_ble.png" if "ble" in R else ""), ""]
    return "\n".join(L)


def main():
    ap = argparse.ArgumentParser(description="Validación cuantitativa del Holter (PROTOCOLO_VALIDACION.md)")
    ap.add_argument("--bin", required=True, help=".BIN de la sesión (de la SD o 'Exportar .BIN')")
    ap.add_argument("--nodo", help="log serial del Nodo (python/log_serial.py) con las líneas R")
    ap.add_argument("--nav", help="CSV del navegador (botón 'Descargar CSV de prueba')")
    ap.add_argument("--out", default="resultados", help="carpeta de salida")
    ap.add_argument("--permitir-produccion", action="store_true",
                    help="analizar igual un .BIN sin la marca del build de prueba (sin RAM ni latencia SD)")
    a = ap.parse_args()
    try:
        run(a.bin, a.out, a.nodo, a.nav, allow_production=a.permitir_produccion)
    except holter_bin.NotTestBuild as e:
        sys.exit("ERROR: %s" % e)
    print("Listo: %s" % os.path.join(a.out, "resumen.md"))


if __name__ == "__main__":
    main()
