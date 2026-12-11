#!/usr/bin/env python3
"""sim_verificar.py - Corre el análisis REAL (python/validacion/informe.py) sobre la sesión simulada (.BIN escrito por el
código del firmware, log del Nodo y CSV del test_mode.js del navegador) y compara cada cifra con lo inyectado.
Además prueba traductor_bin.py y comparar_bin.py sobre el mismo .BIN. Sale con código 1 si algo no cuadra.
Uso: python3 sim_verificar.py <carpeta de la simulación>"""
import glob
import json
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PY = os.path.normpath(os.path.join(HERE, "..", "..", "python"))
sys.path.insert(0, os.path.join(PY, "validacion"))
sys.path.insert(0, PY)
import informe  # noqa: E402
import sesion  # noqa: E402

d = sys.argv[1] if len(sys.argv) > 1 else "."
fails = []


def check(cond, msg):
    print(("  OK   " if cond else "  FALLA ") + msg)
    if not cond:
        fails.append(msg)


V = {}
for line in open(os.path.join(d, "verdad.txt")):
    k, v = line.split()
    V[k] = float(v)
VR = json.load(open(os.path.join(d, "verdad_red.json")))
binp = glob.glob(os.path.join(d, "sd", "*.BIN"))[0]
out = os.path.join(d, "resultados")
shutil.rmtree(out, ignore_errors=True)

print("== informe.py (análisis real) ==")
R = informe.run(binp, out, os.path.join(d, "nodo.log"), os.path.join(d, "nav.csv"))
check(R["period"] == 330 and R["instr"] == 1 and not R.get("no_marker"), "marca del build de prueba: periodo 330 s, v1")
check(R["bad_frames"] == 0 and R["ecg_gaps"] == 0, "sin tramas dañadas ni cortes del ECG")
for f in ("resumen.md", "0_cronograma.png", "1_ecg_snr.png", "2_presion.png", "3_sistema.png", "4_ble.png",
          "ecg_snr.csv", "presion_ciclos.csv", "sistema.csv", "paquetes.csv"):
    check(os.path.getsize(os.path.join(out, f)) > 0, "salida %s" % f)

print("== ECG ==")
e = R["ecg"]
for c in sesion.ECG_CONDITIONS:
    s = e[c]
    check(s["n"] == 10 and s["n_cand"] == 10 and s["no_comp_pct"] == 0,
          "%s: 10 de 10 ventanas computables (n=%d, no comp. %s %%)" % (c, s["n"], s["no_comp_pct"]))
    check(s["con_presion"]["n"] >= 2 and s["sin_presion"]["n"] + s["con_presion"]["n"] == 10,
          "%s: ventanas con presión %d, sin presión %d" % (c, s["con_presion"]["n"], s["sin_presion"]["n"]))
check(e["Reposo"]["median"] > max(e["Ejercicio"]["median"], e["Golpes"]["median"]) + 3,
      "SNR: reposo %.1f dB claramente sobre ejercicio %.1f y golpes %.1f" % (
          e["Reposo"]["median"], e["Ejercicio"]["median"], e["Golpes"]["median"]))

print("== Presión ==")
names = [(r["name"], r["cond"]) for r in R["prs"]]
check(names == [("P1", "Reposo"), ("P2", "Ejercicio"), ("P3", "Golpes")], "ciclos y fases: %s" % names)
for r, k, tol in zip(R["prs"], ("P1", "P2", "P3"), (0.05, 0.15, 0.05)):
    tr = V["rate_" + k]
    check(not r["motivo"] and abs(r["r_mean"] - tr) <= tol,
          "%s: tasa %.3f mmHg/s (inyectada %.2f, tol ±%.2f), e_r %+.3f, σ_r %.3f" % (k, r["r_mean"], tr, tol, r["e_r"],
                                                                                r["sigma_r"]))
    check(abs(r["t_start"] - V["start_" + k]) < 6, "%s: empieza a los %.1f s (planificado %.0f s)" % (
        k, r["t_start"], V["start_" + k]))
check(abs(R["floor"] - 0.17) <= 0.03, "ruido de piso P1 %.3f mmHg (inyectado 0,17)" % R["floor"])

print("== RAM y SD ==")
s = R["sys"]
exp_l = int(V["sd_max_ms"] * 10 + 0.5) / 10.0
check(abs(s["l_max_ms"] - exp_l) <= 0.1, "L_SD máx %.1f ms (real %.3f ms)" % (s["l_max_ms"], V["sd_max_ms"]))
check(abs(s["l_max_t"] - V["sd_max_t"]) <= 11, "en la ventana de los %.0f s (ocurrió a los %.1f s)" % (s["l_max_t"],
                                                                                                    V["sd_max_t"]))
check(s["frames"] == int(V["sd_frames"]), "tramas medidas en las ventanas emitidas %d (real %d; %d en toda la sesión, "
      "las de antes del 1er tick y después del último no se informan)" % (s["frames"], V["sd_frames"], V["sd_frames_all"]))
check(s["ram_peak_b"] == ((int(V["ram_peak"]) + 15) // 16) * 16, "RAM pico %d B (real %d)" % (s["ram_peak_b"],
                                                                                             V["ram_peak"]))
check(s["ram_static_b"] == int(V["ram_static"]), "RAM reservada %d B" % s["ram_static_b"])
check(s["dropped_ecg"] == 0 and s["dropped_prs"] == 0 and s["l_ok"], "0 bloques perdidos y criterio de 1,2 s cumplido")

print("== BLE ==")
b = R["ble"]
check(b["n_gen"] == VR["n_gen"], "paquetes generados %d (real %d)" % (b["n_gen"], VR["n_gen"]))
check(b["got_nodo"] == VR["got_nodo"], "recibidos en el Nodo %d (real %d)" % (b["got_nodo"], VR["got_nodo"]))
check(b["got_nav"] == VR["got_nav"], "recibidos en el navegador %d (real %d)" % (b["got_nav"], VR["got_nav"]))
check(b["serial_lost"] == 0, "sin llegadas perdidas en el serial del Nodo")
exp_l1 = VR["l1_median"] - VR["l1_min"]
check(abs(b["l1_median"] - exp_l1) <= 1.0, "latencia BLE mediana %.1f ms (real %.1f - L_min %.1f = %.1f)" % (
    b["l1_median"], VR["l1_median"], VR["l1_min"], exp_l1))
check(abs(b["l2_median"] - VR["l2_median"]) <= 2.5, "latencia Nodo→navegador mediana %.1f ms (real %.1f)" % (
    b["l2_median"], VR["l2_median"]))

print("== traductor_bin.py y comparar_bin.py ==")
t = subprocess.run([sys.executable, os.path.join(PY, "traductor_bin.py"), binp, "--sin-ecg"], capture_output=True,
                   text=True)
check(t.returncode == 0 and "CIERRE" in t.stdout and "EVENTOS" in t.stdout and "DANADA" not in t.stdout,
      "traductor: %d filas sin errores" % len(t.stdout.splitlines()))
raw = open(binp, "rb").read()
nav_bin = os.path.join(d, "navegador_f0.BIN")
open(nav_bin, "wb").write(raw[:len(raw) - 8 * 512])      # la copia del navegador: le faltan las 8 últimas
c = subprocess.run([sys.executable, os.path.join(PY, "comparar_bin.py"), binp, nav_bin], capture_output=True, text=True)
check(c.returncode == 0 and "RESULTADO: OK" in c.stdout, "comparar (copia sana): OK")
bad = bytearray(raw[:len(raw) - 8 * 512])
bad[512 * 100 + 77] ^= 0x10
open(nav_bin, "wb").write(bytes(bad))
c = subprocess.run([sys.executable, os.path.join(PY, "comparar_bin.py"), binp, nav_bin], capture_output=True, text=True)
check(c.returncode == 1 and "DISTINTA #100" in c.stdout, "comparar (copia alterada): detecta la trama #100")

print()
print("SIMULACIÓN: %s" % ("TODO OK" if not fails else "%d FALLA(S)" % len(fails)))
sys.exit(1 if fails else 0)
