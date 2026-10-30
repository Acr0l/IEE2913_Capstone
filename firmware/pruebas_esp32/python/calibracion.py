#!/usr/bin/env python3
"""Calibración mmHg <-> mV del banco de presión (ESP32, firmware presion.cpp).

Modo por defecto (AUTOMÁTICO, sin manómetro):
  1. Mide el cero con la válvula abierta.
  2. Para cada escalón (por defecto 20, 50, 80, 100, 130, 160, 200, 250, 300 mmHg según
     la conversión actual del ESP32): infla, cierra la válvula, espera a que se asiente
     y guarda el promedio de DC [mV], ruido, AC y fuga. No pregunta nada.
  3. Baja por los mismos escalones, ventea y mide el cero final.
  4. Guarda CSV (puntos y señal cruda), resumen y PNG.
  Sin referencia los "mmHg" son los que calcula el ESP32 con su offset/pendiente actuales:
  sirve para ver niveles de mV, ruido, fuga, repetibilidad y saturación del ADC.

Modo --manometro: en cada escalón pide la lectura de un manómetro de referencia,
  ajusta mV = offset + pendiente·mmHg (R², residuos, no linealidad, histéresis)
  y ofrece enviar CAL/OFFSET al ESP32.

Uso:  python calibracion.py --port COM5
      python calibracion.py --port COM5 --pasos 50,100,150,200,250,300 --sin-bajada
      python calibracion.py --port COM5 --manometro
Cierra el panel (presion.py) antes: no pueden usar el puerto a la vez.
Ctrl+C en cualquier momento = bomba apagada y válvula abierta.
"""
import argparse
import collections
import csv
import itertools
import sys
import threading
import time
from datetime import datetime

import numpy as np
import serial

FS = 200
S_FIELDS = ["fault", "vno",
            "p_en", "p_tgt", "p_phys", "p_hz", "p_ss", "p_ss0", "p_ssms", "p_inv",
            "v_en", "v_tgt", "v_phys", "v_hz", "v_ss", "v_ss0", "v_ssms", "v_inv",
            "off", "slp", "lim", "wdt"]


class Abort(Exception):
    pass


# --------------------------------------------------------------------------
# Enlace serial: lector en hilo, PING periódico (watchdog del firmware), CSV crudo
# --------------------------------------------------------------------------
class Link:
    def __init__(self, port, baud, raw_csv):
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = port, baud, 0.1
        s.dtr = False
        s.rts = False
        s.open()
        self.ser = s
        self.lock = threading.Lock()
        self.wlock = threading.Lock()
        self.buf = collections.deque(maxlen=FS * 60)     # (t_s, mmHg_fw, dc_mV, ac_mV)
        self.status = {}
        self.msgs = collections.deque(maxlen=100)
        self.failure = None
        self.alive = True
        self.label = "inicio"
        self.raw_f = open(raw_csv, "w", newline="")
        self.raw_w = csv.writer(self.raw_f)
        self.raw_w.writerow(["t_s", "mmHg_fw", "dc_mV", "ac_mV", "bomba_pin_pct", "valvula_pin_pct", "etapa"])
        threading.Thread(target=self._rx, daemon=True).start()
        threading.Thread(target=self._ping, daemon=True).start()

    def _rx(self):
        while self.alive:
            try:
                line = self.ser.readline().decode("ascii", "ignore").strip()
            except Exception as e:
                self.failure = "puerto: %s" % e
                break
            if not line:
                continue
            if line.startswith("D,"):
                f = line.split(",")
                if len(f) < 8:          # firmware nuevo agrega shunt_uV y vbus_mV al final
                    continue
                try:
                    v = [float(x) for x in f[1:]]
                except ValueError:
                    continue
                with self.lock:
                    self.buf.append((v[0] / 1000.0, v[1], v[2], v[3]))
                    self.raw_w.writerow(["%.3f" % (v[0] / 1000.0), "%.2f" % v[1], "%.1f" % v[2], "%.1f" % v[3],
                                         "%.1f" % v[5], "%.1f" % v[6], self.label])
            elif line.startswith("S,"):
                f = line.split(",")
                try:
                    self.status = {k: (x if k == "fault" else float(x)) for k, x in zip(S_FIELDS, f[1:])}
                except ValueError:
                    pass
            elif line.startswith(("E,", "I,")):
                self.msgs.append((time.time(), line))
                if line.startswith("E,"):
                    print("\n  [ESP32] " + line)
                    if "FALLA" in line or "LINK" in line:
                        self.failure = line

    def _ping(self):
        while self.alive:
            self.send("PING")
            time.sleep(0.4)

    def send(self, line):
        try:
            with self.wlock:
                self.ser.write((line + "\n").encode())
        except Exception as e:
            self.failure = "envío: %s" % e

    def recent(self, sec):
        n = max(1, int(sec * FS))
        with self.lock:
            rows = list(itertools.islice(reversed(self.buf), n))[::-1]
        return np.array(rows, float).reshape(-1, 4)

    def p_now(self):
        r = self.recent(0.1)
        return float(r[:, 1].mean()) if len(r) else float("nan")

    def check(self):
        if self.failure:
            raise Abort(self.failure)

    def close(self):
        self.alive = False
        time.sleep(0.15)
        try:
            self.ser.close()
        except Exception:
            pass
        with self.lock:
            self.raw_f.close()


# --------------------------------------------------------------------------
# Actuadores
# --------------------------------------------------------------------------
def valve(L, opening):
    """opening: 0 = cerrada (retiene), 100 = abierta (ventea). Resuelve NA/NC con el estado del ESP32."""
    vno = L.status.get("vno", 1) != 0
    if vno:
        if opening >= 100:
            L.send("VALVE OFF")
        else:
            L.send("VALVE DUTY %.1f" % (100 - opening))
            L.send("VALVE ON")
    else:
        if opening <= 0:
            L.send("VALVE OFF")
        else:
            L.send("VALVE DUTY %.1f" % opening)
            L.send("VALVE ON")


def wait(L, sec):
    t0 = time.time()
    while time.time() - t0 < sec:
        L.check()
        time.sleep(0.02)


def go_to(L, a, tgt):
    """Lleva la presión (según el ESP32) a tgt ± tol, con la válvula cerrada al final."""
    pmax = tgt + 12
    for _ in range(8):
        L.check()
        p = L.p_now()
        if p < tgt - a.tol:
            valve(L, 0)
            L.send("PUMP DUTY %.1f" % a.duty)
            L.send("PUMP ON")
            t0 = time.time()
            try:
                while L.p_now() < tgt - a.adelanto:
                    L.check()
                    if L.p_now() > pmax:
                        break
                    if time.time() - t0 > 90:
                        raise Abort("la presión no sube a %.0f mmHg (¿fuga, bomba, válvula abierta?)" % tgt)
                    time.sleep(0.005)
            finally:
                L.send("PUMP OFF")
        elif p > tgt + a.tol:
            valve(L, a.apertura)
            t0 = time.time()
            try:
                while L.p_now() > tgt + a.adelanto:
                    L.check()
                    if time.time() - t0 > 90:
                        raise Abort("la presión no baja a %.0f mmHg" % tgt)
                    time.sleep(0.005)
            finally:
                valve(L, 0)
        else:
            return True
        wait(L, 2.0)        # deja pasar el transitorio térmico antes de corregir otra vez
    return abs(L.p_now() - tgt) <= 2 * a.tol


def drift(r):
    """Pendiente (unidad/s) de mmHg y mV sobre un bloque de muestras."""
    if len(r) < 20:
        return float("nan"), float("nan")
    t = r[:, 0] - r[0, 0]
    return float(np.polyfit(t, r[:, 1], 1)[0]), float(np.polyfit(t, r[:, 2], 1)[0])


def settle(L, a):
    t0 = time.time()
    while True:
        L.check()
        r = L.recent(2.0)
        d, _ = drift(r)
        el = time.time() - t0
        print("\r   asentando %4.1f s · p_esp %6.1f mmHg · DC %7.1f mV · deriva %+5.2f mmHg/s   " %
              (el, r[:, 1].mean(), r[:, 2].mean(), d), end="", flush=True)
        if el >= a.asentar and (abs(d) < a.deriva_max or el >= a.asentar + 15):
            print()
            return
        time.sleep(0.25)


def snapshot(L, a):
    r = L.recent(a.prom)
    rd = L.recent(2.0)
    d_mm, d_mv = drift(rd)
    return {"dc_mV": r[:, 2].mean(), "dc_std_mV": r[:, 2].std(), "ac_mV": r[:, 3].mean(),
            "fw_mmHg": r[:, 1].mean(), "deriva_mmHg_s": d_mm, "deriva_mV_s": d_mv, "n": len(r)}


def ask_point(L, a, nominal):
    while True:
        L.check()
        try:
            input("   >> Mira el manómetro y presiona Enter EN EL MISMO INSTANTE en que lo lees... ")
        except EOFError:
            raise Abort("entrada cerrada")
        s = snapshot(L, a)
        print("      capturado: DC %.1f mV (σ %.2f mV) · el ESP32 estima %.1f mmHg · deriva %+.2f mmHg/s" %
              (s["dc_mV"], s["dc_std_mV"], s["fw_mmHg"], s["deriva_mmHg_s"]))
        txt = input("      Lectura del manómetro [mmHg]  (r = recapturar, s = saltar, q = terminar): ").strip().lower()
        if txt == "r":
            continue
        if txt == "s":
            return None
        if txt == "q":
            raise KeyboardInterrupt
        try:
            ref = float(txt.replace(",", "."))
        except ValueError:
            print("      no es un número, otra vez.")
            continue
        if not -5 <= ref <= 330:
            print("      fuera de rango (-5..330), otra vez.")
            continue
        if abs(ref - nominal) > 40:
            if input("      %.1f está lejos del escalón %.0f. ¿Seguro? [s/N] " % (ref, nominal)).strip().lower() != "s":
                continue
        s["ref"] = ref
        return s


# --------------------------------------------------------------------------
# Análisis
# --------------------------------------------------------------------------
def analyze(pts, prefix, slope_fw, off_fw):
    P = np.array([p["ref"] for p in pts], float)
    V = np.array([p["dc_mV"] for p in pts], float)
    if len(P) < 3 or np.ptp(P) < 20:
        print("Muy pocos puntos para ajustar.")
        return None
    b, a0 = np.polyfit(P, V, 1)
    res_mV = V - (a0 + b * P)
    res_mm = res_mV / b
    r2 = 1 - np.sum(res_mV ** 2) / np.sum((V - V.mean()) ** 2)
    c2 = np.polyfit(P, V, 2)
    fs = np.ptp(P)
    curv_mm = c2[0] * (fs / 2) ** 2 / b          # flecha de la parábola a media escala [mmHg]
    noise_mm = np.median([p["dc_std_mV"] for p in pts]) / b

    out = []
    out.append("=" * 72)
    out.append("RESULTADO  (%d puntos, %.0f a %.0f mmHg)" % (len(P), P.min(), P.max()))
    out.append("  mV = %.2f + %.4f · mmHg" % (a0, b))
    out.append("  1 mmHg = %.4f mV        1 mV = %.4f mmHg" % (b, 1 / b))
    out.append("  (firmware actual: offset %.1f mV, %.4f mV/mmHg)" % (off_fw, slope_fw))
    out.append("  R² = %.6f" % r2)
    out.append("  Residuo máx. %.2f mmHg · RMS %.2f mmHg · no linealidad %.2f %% de %.0f mmHg" %
               (np.abs(res_mm).max(), np.sqrt(np.mean(res_mm ** 2)), 100 * np.abs(res_mm).max() / fs, fs))
    out.append("  Curvatura (ajuste cuadrático): %+.2f mmHg a media escala %s" %
               (curv_mm, "→ prácticamente lineal" if abs(curv_mm) < 1.0 else "→ hay curvatura apreciable"))
    out.append("  Ruido típico de DC (σ por muestra): %.2f mmHg" % noise_mm)
    out.append("")
    out.append("  %-5s %7s %9s %9s %8s %9s" % ("dir", "ref", "DC [mV]", "res[mmHg]", "σ [mmHg]", "fuga[/s]"))
    for p, r in zip(pts, res_mm):
        out.append("  %-5s %7.1f %9.1f %+9.2f %8.2f %+9.2f" % (p["dir"], p["ref"], p["dc_mV"], r,
                                                             p["dc_std_mV"] / b, p["deriva_mmHg_s"]))
    up = {p["nominal"]: r for p, r in zip(pts, res_mm) if p["dir"] == "sube"}
    dn = {p["nominal"]: r for p, r in zip(pts, res_mm) if p["dir"] == "baja"}
    both = sorted(set(up) & set(dn))
    if both:
        h = [up[k] - dn[k] for k in both]
        out.append("")
        out.append("  Histéresis (subida − bajada): máx %.2f mmHg en %s mmHg" %
                   (max(h, key=abs), both[int(np.argmax(np.abs(h)))]))
    z = [p for p in pts if p["dir"] == "cero"]
    if len(z) >= 2:
        out.append("  Deriva del cero entre inicio y fin: %+.2f mmHg" % ((z[-1]["dc_mV"] - z[0]["dc_mV"]) / b))
    if V.max() > 2900:
        out.append("  OJO: hay puntos sobre 2.9 V; el ADC del ESP32 a 11 dB pierde linealidad cerca de 3.1 V.")
    out.append("=" * 72)
    txt = "\n".join(out)
    print(txt)
    with open(prefix + "_resumen.txt", "w", encoding="utf-8") as f:
        f.write(txt + "\n")

    try:
        import matplotlib
        import matplotlib.pyplot as plt
        fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(8, 7), sharex=True,
                                       gridspec_kw={"height_ratios": [3, 2]})
        xx = np.linspace(0, P.max() * 1.03, 100)
        ax1.plot(xx, a0 + b * xx, "-", color="#1f4e9c", lw=1,
                 label="ajuste: %.1f + %.4f·P  (R²=%.5f)" % (a0, b, r2))
        for d, m, c in (("cero", "s", "k"), ("sube", "^", "#2e7d32"), ("baja", "v", "#c62828")):
            sel = [i for i, p in enumerate(pts) if p["dir"] == d]
            if sel:
                ax1.plot(P[sel], V[sel], m, color=c, label=d)
                ax2.plot(P[sel], res_mm[sel], m + "-" if d != "cero" else m, color=c, lw=0.8)
        ax1.set_ylabel("DC [mV]")
        ax1.legend(loc="upper left", fontsize=8)
        ax1.grid(alpha=0.3)
        ax2.axhline(0, color="#555", lw=0.8)
        ax2.set_ylabel("residuo [mmHg]")
        ax2.set_xlabel("presión de referencia [mmHg]")
        ax2.grid(alpha=0.3)
        fig.tight_layout()
        fig.savefig(prefix + ".png", dpi=120)
        print("Gráfico: %s.png" % prefix)
        if matplotlib.get_backend().lower() != "agg":
            plt.show(block=False)
            plt.pause(0.5)
    except Exception as e:
        print("(sin gráfico: %s)" % e)
    return a0, b


def summary_noref(pts, prefix, slope_fw, off_fw):
    """Resumen sin referencia: niveles de mV por escalón, ruido, fuga y repetibilidad."""
    out = ["=" * 78,
           "RESULTADO SIN REFERENCIA  (%d puntos)" % len(pts),
           "  mmHg_esp = (DC - %.1f) / %.4f   <- conversión ACTUAL del firmware, no medida" % (off_fw, slope_fw),
           "",
           "  %-5s %6s %9s %9s %8s %9s %10s %9s" % ("dir", "escalón", "mmHg_esp", "DC [mV]", "σ [mV]",
                                                   "AC [mV]", "fuga mmHg/s", "ΔmV/escalón")]
    prev = None
    for p in pts:
        dmv = "" if prev is None or p["nominal"] == prev["nominal"] else "%+.1f" % (p["dc_mV"] - prev["dc_mV"])
        out.append("  %-5s %6.0f %9.1f %9.1f %8.2f %9.1f %+10.2f %9s" % (
            p["dir"], p["nominal"], p["fw_mmHg"], p["dc_mV"], p["dc_std_mV"], p["ac_mV"], p["deriva_mmHg_s"], dmv))
        prev = p
    V = np.array([p["dc_mV"] for p in pts])
    out.append("")
    out.append("  DC mínimo %.1f mV · máximo %.1f mV · ruido típico σ %.2f mV" %
               (V.min(), V.max(), np.median([p["dc_std_mV"] for p in pts])))
    z = [p for p in pts if p["dir"] == "cero"]
    if len(z) >= 2:
        out.append("  Cero inicial %.1f mV · final %.1f mV · deriva %+.1f mV" %
                   (z[0]["dc_mV"], z[-1]["dc_mV"], z[-1]["dc_mV"] - z[0]["dc_mV"]))
    if V.max() > 2900:
        out.append("  OJO: hay puntos sobre 2.9 V; el ADC del ESP32 a 11 dB pierde linealidad cerca de 3.1 V.")
    out.append("  Para obtener mV/mmHg reales hace falta una referencia: python calibracion.py --manometro")
    out.append("=" * 78)
    txt = "\n".join(out)
    print(txt)
    with open(prefix + "_resumen.txt", "w", encoding="utf-8") as f:
        f.write(txt + "\n")
    try:
        import matplotlib
        import matplotlib.pyplot as plt
        fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(8, 7), sharex=True, gridspec_kw={"height_ratios": [3, 2]})
        for d, m, c in (("cero", "s", "k"), ("sube", "^-", "#2e7d32"), ("baja", "v-", "#c62828")):
            sel = [p for p in pts if p["dir"] == d]
            if sel:
                x = [p["fw_mmHg"] for p in sel]
                ax1.plot(x, [p["dc_mV"] for p in sel], m, color=c, lw=0.8, label=d)
                ax2.plot(x, [p["dc_std_mV"] for p in sel], m, color=c, lw=0.8)
        ax1.set_ylabel("DC [mV]")
        ax1.legend(loc="upper left", fontsize=8)
        ax1.grid(alpha=0.3)
        ax2.set_ylabel("ruido σ [mV]")
        ax2.set_xlabel("presión estimada por el ESP32 [mmHg]")
        ax2.grid(alpha=0.3)
        fig.tight_layout()
        fig.savefig(prefix + ".png", dpi=120)
        print("Gráfico: %s.png" % prefix)
        if matplotlib.get_backend().lower() != "agg":
            plt.show(block=False)
            plt.pause(0.5)
    except Exception as e:
        print("(sin gráfico: %s)" % e)


def save_points(pts, path):
    keys = ["dir", "nominal", "ref", "dc_mV", "dc_std_mV", "ac_mV", "fw_mmHg", "deriva_mmHg_s", "deriva_mV_s", "n", "t"]
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(keys)
        for p in pts:
            w.writerow([("" if np.isnan(p[k]) else "%.4f" % p[k]) if isinstance(p[k], float) else p[k]
                        for k in keys])


# --------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description="Calibración mmHg <-> mV del banco de presión")
    ap.add_argument("--port", required=True)
    ap.add_argument("--baud", type=int, default=460800)
    ap.add_argument("--pasos", default="20,50,80,100,130,160,200,250,300", help="escalones en mmHg, separados por coma")
    ap.add_argument("--manometro", action="store_true",
                    help="pedir la lectura de un manómetro de referencia en cada escalón y ajustar la recta")
    ap.add_argument("--sin-bajada", action="store_true", help="no repetir los escalones bajando (sin histéresis)")
    ap.add_argument("--duty", type=float, default=50, help="duty de la bomba al inflar [%%] (bajo = menos sobrepaso)")
    ap.add_argument("--apertura", type=float, default=40, help="apertura de válvula al bajar de escalón [%%]")
    ap.add_argument("--tol", type=float, default=3.0, help="tolerancia del escalón [mmHg]")
    ap.add_argument("--adelanto", type=float, default=1.5, help="apaga la bomba este tanto antes [mmHg]")
    ap.add_argument("--asentar", type=float, default=5.0, help="espera mínima tras llegar [s]")
    ap.add_argument("--deriva-max", type=float, default=0.3, help="deriva aceptable para medir [mmHg/s]")
    ap.add_argument("--prom", type=float, default=1.0, help="segundos promediados en cada captura")
    a = ap.parse_args()

    steps = sorted({float(x) for x in a.pasos.split(",") if x.strip()})
    if not steps or steps[0] < 5 or steps[-1] > 300:
        sys.exit("los escalones deben estar entre 5 y 300 mmHg")
    plan = [("sube", s) for s in steps]
    if not a.sin_bajada:
        plan += [("baja", s) for s in reversed(steps[:-1])]

    prefix = datetime.now().strftime("calib_%Y%m%d_%H%M%S")
    L = Link(a.port, a.baud, prefix + "_crudo.csv")
    pts = []
    lim0 = None
    try:
        t0 = time.time()
        while not (L.status and len(L.buf) > FS):
            if time.time() - t0 > 4:
                raise Abort("no llegan datos del ESP32 (¿puerto/baud correctos? ¿panel cerrado?)")
            time.sleep(0.05)
        st = L.status
        lim0, slope_fw, off_fw = st["lim"], st["slp"], st["off"]
        if st["fault"] != "OK":
            print("Falla enclavada (%s), intento CLEAR..." % st["fault"])
            L.send("CLEAR")
            time.sleep(0.5)
        L.send("ALLOFF")
        L.send("VALVE SS 0 0 0")
        need = min(320.0, steps[-1] + 15)
        if lim0 < need:
            L.send("LIMIT %.0f" % need)
            print("Límite de sobrepresión subido temporalmente de %.0f a %.0f mmHg." % (lim0, need))
        time.sleep(0.4)
        L.failure = None

        print("\nPlan: cero → %s → cero  (%s)" %
              (" → ".join("%.0f" % s for _, s in plan),
               "%d lecturas de manómetro" % len(plan) if a.manometro else "automático, sin preguntas"))
        print("Válvula %s. Ctrl+C = paro (bomba off, válvula abierta).\n" %
              ("NA" if st.get("vno", 1) else "NC"))
        input("Manga/volumen conectado%s. Presiona Enter para empezar... " %
              (" y manómetro en T" if a.manometro else ""))

        # ---- cero inicial
        L.label = "cero"
        valve(L, 100)
        print("\n[cero] venteando...")
        wait(L, 5)
        s = snapshot(L, a)
        s.update(dir="cero", nominal=0.0, ref=0.0, t=time.time())
        pts.append(s)
        print("   cero: DC %.1f mV (σ %.2f)" % (s["dc_mV"], s["dc_std_mV"]))

        for i, (d, tgt) in enumerate(plan, 1):
            L.label = "%s_%g" % (d, tgt)
            print("\n[%d/%d] %s a %.0f mmHg" % (i, len(plan), d, tgt))
            if not go_to(L, a, tgt):
                print("   no quedó exacto en el escalón (no importa: vale la lectura del manómetro)")
            settle(L, a)
            if a.manometro:
                s = ask_point(L, a, tgt)
                if s is None:
                    print("   saltado")
                    continue
            else:
                s = snapshot(L, a)
                s["ref"] = float("nan")
                print("   guardado: DC %.1f mV (σ %.2f) · ESP32 %.1f mmHg · fuga %+.2f mmHg/s" %
                      (s["dc_mV"], s["dc_std_mV"], s["fw_mmHg"], s["deriva_mmHg_s"]))
            s.update(dir=d, nominal=tgt, t=time.time())
            pts.append(s)
            save_points(pts, prefix + "_puntos.csv")

        # ---- cero final
        L.label = "cero_fin"
        valve(L, 100)
        print("\n[cero final] venteando...")
        wait(L, 8)
        s = snapshot(L, a)
        s.update(dir="cero", nominal=0.0, ref=0.0, t=time.time())
        pts.append(s)
    except KeyboardInterrupt:
        print("\nInterrumpido por el usuario.")
    except Abort as e:
        print("\nABORTADO: %s" % e)
    finally:
        L.send("ALLOFF")
        time.sleep(0.2)

    if pts:
        save_points(pts, prefix + "_puntos.csv")
        print("\nPuntos: %s_puntos.csv · señal cruda: %s_crudo.csv" % (prefix, prefix))
        if not a.manometro:
            summary_noref(pts, prefix, L.status.get("slp", 0), L.status.get("off", 0))
            fit = None
        else:
            fit = analyze(pts, prefix, L.status.get("slp", 0), L.status.get("off", 0))
        if fit and 2 <= fit[1] <= 30:
            off, slp = fit
            if input("\n¿Enviar al ESP32  CAL %.4f  y offset %.1f mV? [s/N] " % (slp, off)).strip().lower() == "s":
                L.send("CAL %.4f" % slp)
                tsend = time.time()
                L.send("OFFSET %.1f" % off)
                time.sleep(0.6)
                if any(t > tsend and "desconocido" in m for t, m in L.msgs):
                    print("Tu firmware no tiene OFFSET: hago ZERO (válvula abierta, a atmósfera).")
                    L.send("ZERO")
                    time.sleep(0.8)
                print("Listo: ahora %.1f mV offset · %.4f mV/mmHg" % (L.status.get("off", 0), L.status.get("slp", 0)))
    if lim0 is not None:
        L.send("LIMIT %.0f" % lim0)
        time.sleep(0.2)
    L.close()
    try:                                   # deja la ventana del gráfico abierta hasta que la cierres
        import matplotlib.pyplot as plt
        if plt.get_fignums():
            print("Cierra la ventana del gráfico para terminar.")
            plt.show()
    except Exception:
        pass


if __name__ == "__main__":
    main()
