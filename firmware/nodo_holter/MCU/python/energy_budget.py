#!/usr/bin/env python3
"""
energy_budget.py - Paso 16: recalcula el presupuesto de energia diario (Tabla XXXIV) con los tiempos reales.

No trae corrientes inventadas: cada bloque se declara en un JSON con valores MEDIDOS (ver energy_params.example.json).
Energia por dia de un bloque = V * I * t_activo_por_evento * eventos_por_dia / 3600  [Wh]  (+ consumo permanente).

Uso:
    python energy_budget.py energy_params.json
    python energy_budget.py energy_params.json --cycle-s 58.4 --cycles 40      # tiempos reales de verify_session.py

Cada bloque: {"nombre": ..., "v": voltios, "i_a": amperes, "t_s": segundos activo por evento,
              "eventos_dia": n}  o bien  {"nombre": ..., "v": ..., "i_a": ..., "permanente": true}
Un bloque con "t_s": "ciclo" usa la duracion de ciclo (--cycle-s o "ciclo_s" del JSON) y "eventos_dia": "ciclos".
"""
import argparse
import json
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("params")
    ap.add_argument("--cycle-s", type=float, help="duracion presurizada media por ciclo [s] (anula ciclo_s del JSON)")
    ap.add_argument("--cycles", type=int, help="ciclos por dia (anula ciclos_dia del JSON)")
    ap.add_argument("--battery-wh", type=float, help="energia util del pack [Wh] (anula bateria_wh del JSON)")
    a = ap.parse_args()
    with open(a.params, encoding="utf-8") as f:
        p = json.load(f)
    cycle_s = a.cycle_s if a.cycle_s is not None else p.get("ciclo_s")
    cycles = a.cycles if a.cycles is not None else p.get("ciclos_dia", 40)
    batt = a.battery_wh if a.battery_wh is not None else p.get("bateria_wh")
    rows, total, missing = [], 0.0, []
    for b in p["bloques"]:
        v, i = b.get("v"), b.get("i_a")
        if v is None or i is None:
            missing.append(b["nombre"])
            continue
        if b.get("permanente"):
            wh = v * i * 24.0
        else:
            t, n = b.get("t_s"), b.get("eventos_dia")
            if t == "ciclo":
                t = cycle_s
            if n == "ciclos":
                n = cycles
            if t is None or n is None:
                missing.append(b["nombre"])
                continue
            wh = v * i * t * n / 3600.0
        rows.append((b["nombre"], wh))
        total += wh
    w = max([len(r[0]) for r in rows] + [10])
    for name, wh in rows:
        print("%-*s  %7.3f Wh/dia  (%4.1f %%)" % (w, name, wh, 100 * wh / total if total else 0))
    print("%-*s  %7.3f Wh/dia" % (w, "TOTAL", total))
    if missing:
        print("\nFALTAN valores medidos en: " + ", ".join(missing) + " (el total NO es completo)")
    if batt and total:
        print("Autonomia estimada: %.1f h con %.1f Wh utiles (requisito VT-17: >= 28,8 h)" % (24.0 * batt / total, batt))
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
