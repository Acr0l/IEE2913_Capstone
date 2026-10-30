#!/usr/bin/env python3
"""VT-06 — Calibración del sensor de presión contra manómetro de referencia (ESP32, firmware presion.cpp).

Montaje: manómetro de referencia en T sobre el mismo circuito neumático que el sensor bajo prueba.
Ficha: rampa 0-300 mmHg, pares (lectura ADC, manómetro) y recta de ajuste.
  Aceptación: tras el ajuste lineal, error <= ±3 mmHg en 0-300 mmHg (PRS-3)
              y resolución de la ruta DC <= 0,5 mmHg (PRS-2 / PRSS-04).

Modos de captura (los dos guardan la señal cruda completa y el instante de cada marca del operador):
  continuo  (por defecto, el de la ficha). El ESP32 ejecuta un examen: infla en rampa hasta el tope,
            espera y desinfla con pendiente controlada (PID del firmware). El operador mira la aguja y
            presiona Enter en el instante en que cruza cada marca (20, 40, ... mmHg); también puede
            escribir el valor antes y presionar Enter al cruzarlo. El par se arma con la DC en el
            instante de la tecla menos el tiempo de reacción (--reaccion), con una recta local a la rampa.
            De paso mide la tasa de inflado y desinflado (PRS-4).
  escalones Lleva la presión a cada escalón con la válvula cerrada, espera que se asiente y el operador
            escribe la lectura. Más lento pero sin error de reacción: sirve si el continuo no cumple y
            hay que separar el error del sensor del error de lectura.

La resolución se mide con el ruido (σ, quitando la tendencia) de la DC en los tramos estáticos
(ceros con la válvula abierta, escalones y lecturas en la espera del tope), convertido a mmHg con la
pendiente ajustada; se toma el peor tramo y nunca menos de 1 LSB del ADC.

Salida (por defecto en ensayos/datos/VT-06/corrida_NN/):
  crudo.csv   señal a 200 Hz tal como la envía el ESP32 (no se edita)
  marcas.csv  instante (reloj del ESP32) y lectura del manómetro de cada marca
  meta.json   parámetros de la corrida
  pares.csv, ajuste.json, resumen.txt, vt06.png   se regeneran con --analizar

Uso:  python vt06_calibracion.py --port COM5 --operador "B. Landeta" --referencia "aneroide X, ±3 mmHg"
      python vt06_calibracion.py --port COM5 --modo escalones --pasos 0:300:25
      python vt06_calibracion.py --analizar ../../../ensayos/datos/VT-06/corrida_01 --reaccion 0.3
Cierra el panel (presion.py) antes: no pueden usar el puerto a la vez.
Ctrl+C en cualquier momento = bomba apagada y válvula abierta.
"""
import argparse
import collections
import csv
import json
import re
import sys
import threading
import time
from datetime import datetime
from pathlib import Path

import numpy as np

FS = 200
CRUDO_COLS = ["t_s", "mmHg_fw", "dc_mV", "ac_mV", "fase", "bomba_pin_pct", "valvula_pin_pct", "etapa"]
MARCA_COLS = ["n", "tipo", "dir", "ref_mmHg", "t_esp_s", "mmHg_fw_tecla", "t_pc"]
FASES = {0: "reposo", 1: "inflando", 2: "espera", 3: "desinflando", 4: "fin", 5: "abortado"}
DIR_FASE = {1: "sube", 2: "cima", 3: "baja"}

# Parámetros de análisis: valor por defecto (se guardan en meta.json y --analizar puede cambiarlos)
PAR_DEF = {
    "reaccion": 0.25,       # s que tarda el operador en presionar Enter tras ver el cruce
    "media_ventana": 0.25,  # s a cada lado del instante corregido para la recta local (modo continuo)
    "prom": 2.0,            # s promediados antes de la tecla en tramos estáticos
    "ventana_cero": 4.0,    # s promediados en cada cero
    "lsb_mv": 0.8,          # 1 LSB del ADC del ESP32 a 11 dB (≈ 3300 mV / 4096)
    "tol_error": 3.0,       # criterio: |error| máximo tras el ajuste [mmHg]
    "tol_res": 0.5,         # criterio: resolución DC [mmHg]
    "rango": [0.0, 300.0],  # rango que deben cubrir los pares [mmHg]
}
REPO = Path(__file__).resolve().parents[3]


class Abort(Exception):
    pass


# --------------------------------------------------------------------------
# Enlace serial: lector en hilo, PING periódico (watchdog del firmware), CSV crudo de toda la corrida
# --------------------------------------------------------------------------
class Link:
    def __init__(self, port, baud, crudo_path):
        import serial
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = port, baud, 0.1
        s.dtr = False
        s.rts = False
        s.open()
        self.ser = s
        self.lock = threading.Lock()
        self.wlock = threading.Lock()
        self.rows = []                                   # (t_s, mmHg_fw, dc_mV, ac_mV, fase)
        self.status = {}
        self.msgs = collections.deque(maxlen=200)
        self.failure = None
        self.alive = True
        self.label = "inicio"
        self.raw_f = open(crudo_path, "w", newline="")
        self.raw_w = csv.writer(self.raw_f)
        self.raw_w.writerow(CRUDO_COLS)
        threading.Thread(target=self._rx, daemon=True).start()
        threading.Thread(target=self._ping, daemon=True).start()

    def _rx(self):
        from calibracion import S_FIELDS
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
                if len(f) != 8:
                    continue
                try:
                    v = [float(x) for x in f[1:]]
                except ValueError:
                    continue
                with self.lock:
                    self.rows.append((v[0] / 1000.0, v[1], v[2], v[3], v[4]))
                    self.raw_w.writerow(["%.3f" % (v[0] / 1000.0), f[2], f[3], f[4], f[5], f[6], f[7], self.label])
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
                    if "FALLA" in line or "LINK" in line or "ABORTADO" in line:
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

    def cmd(self, line, timeout=1.0):
        """Envía un comando y espera I,OK; un E, del ESP32 aborta."""
        t0 = time.time()
        self.send(line)
        while time.time() - t0 < timeout:
            for tm, m in list(self.msgs):
                if tm >= t0 and m.startswith("E,"):
                    raise Abort("el ESP32 rechazó '%s': %s" % (line, m[2:]))
                if tm >= t0 and m.startswith("I,OK"):
                    return
            time.sleep(0.01)
        raise Abort("sin respuesta a '%s'" % line)

    def recent(self, sec):
        n = max(1, int(sec * FS))
        with self.lock:
            rows = self.rows[-n:]
        return np.array(rows, float).reshape(-1, 5)

    def last(self):
        with self.lock:
            return self.rows[-1] if self.rows else (float("nan"),) * 5

    def p_now(self):
        r = self.recent(0.1)
        return float(r[:, 1].mean()) if len(r) else float("nan")

    def check(self):
        if self.failure:
            raise Abort(self.failure)

    def flush(self):
        with self.lock:
            self.raw_f.flush()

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
# Archivos de la corrida
# --------------------------------------------------------------------------
def parse_lista(s):
    """'20:300:20' (inicio:fin:paso, inclusivo) o '0,50,100'."""
    s = s.strip()
    if ":" in s:
        a, b, p = (float(x) for x in s.split(":"))
        return sorted({round(x, 3) for x in np.arange(a, b + p / 2, p)})
    return sorted({float(x) for x in s.split(",") if x.strip()})


def nueva_corrida(base):
    base.mkdir(parents=True, exist_ok=True)
    nums = [int(m.group(1)) for p in base.iterdir() if (m := re.fullmatch(r"corrida_(\d+)", p.name))]
    d = base / ("corrida_%02d" % (max(nums, default=0) + 1))
    d.mkdir()
    return d


def guardar_marcas(marcas, path):
    with open(path, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(MARCA_COLS)
        for m in marcas:
            w.writerow([m["n"], m["tipo"], m["dir"], "%.2f" % m["ref"], "%.3f" % m["t_esp"],
                        "%.2f" % m["fw_tecla"], m["t_pc"]])


def guardar_meta(meta, d):
    with open(d / "meta.json", "w", encoding="utf-8") as f:
        json.dump(meta, f, ensure_ascii=False, indent=2)


# --------------------------------------------------------------------------
# Captura en vivo
# --------------------------------------------------------------------------
def nueva_marca(L, marcas, tipo, d, ref, row=None):
    row = row or L.last()
    m = {"n": len(marcas) + 1, "tipo": tipo, "dir": d, "ref": float(ref), "t_esp": row[0],
         "fw_tecla": row[1], "t_pc": datetime.now().isoformat(timespec="milliseconds")}
    marcas.append(m)
    return m


def capturar_cero(L, cal, marcas, par, etapa):
    L.label = etapa
    cal.valve(L, 100)
    print("\n[%s] venteando a la atmósfera..." % etapa)
    cal.wait(L, par["ventana_cero"] + 2.0)
    m = nueva_marca(L, marcas, "cero", "cero", 0.0)
    r = L.recent(par["ventana_cero"])
    print("   cero: DC %.1f mV (σ %.2f mV) · el ESP32 estima %.1f mmHg" % (r[:, 2].mean(), r[:, 2].std(), m["fw_tecla"]))


def proxima(marcas, lista, d):
    refs = [m["ref"] for m in marcas if m["dir"] == d]
    if d == "sube":
        c = [x for x in lista if x > (max(refs) if refs else -1e9) + 0.01]
        return min(c) if c else None
    c = [x for x in lista if x < (min(refs) if refs else 1e9) - 0.01]
    return max(c) if c else None


def correr_continuo(L, cal, a, par, marcas, path_marcas):
    lista = parse_lista(a.marcas)
    top = lista[-1]
    duty = 35.0 if a.duty is None else a.duty
    tmax = int(2 * top / abs(a.pendiente) + 90)
    for c in ("EXAM TARGET %.1f" % (top + 5),
              "EXAM PUMP %.1f 1 %.1f 1500" % (duty, min(30.0, duty)),
              "EXAM HOLD %d" % int(a.espera * 1000),
              "EXAM MODE 1",
              "EXAM PID %.2f 2 6 0 30 0 100 1.5" % a.pendiente,
              "EXAM END %.1f" % max(3.0, lista[0] - 10),
              "EXAM TMAX %d" % tmax):
        L.cmd(c)

    capturar_cero(L, cal, marcas, par, "cero_ini")
    guardar_marcas(marcas, path_marcas)

    print("\nRampa: sube a %.0f mmHg con la bomba al %.0f %%, espera %.0f s y baja a %+.1f mmHg/s." %
          (top + 5, duty, a.espera, a.pendiente))
    print("Marcas: %s mmHg (subiendo y bajando)." % ", ".join("%g" % x for x in lista))
    print("  Enter            = la aguja cruza la próxima marca (la que indica el mensaje)")
    print("  <número> Enter   = la aguja cruza ese valor (escríbelo antes y presiona Enter al cruzar)")
    print("  x Enter = borra la última marca · q Enter = detiene el examen")
    print("  En la espera del tope escribe la lectura estática (opcional, suma un punto de ruido/resolución).")
    input("\nCon la vista en el manómetro, presiona Enter para empezar a inflar... ")

    L.label = "rampa"
    L.cmd("EXAM START")
    done = threading.Event()

    def monitor():
        prev, visto = None, False
        while not done.is_set():
            if L.failure:
                print("\n  >> %s — presiona Enter." % L.failure)
                done.set()
                break
            f = int(L.last()[4])
            visto |= f in (1, 2, 3)
            if f != prev and f in (2, 3):
                nxt = proxima(marcas, lista, "baja")
                print("\n  -- %s%s --" % (FASES[f], " · próxima marca bajando: %g" % nxt
                                          if f == 3 and nxt is not None else ""))
            if visto and f in (4, 5):
                print("\n  >> Examen %s. Presiona Enter para seguir." % FASES[f])
                done.set()
            prev = f
            time.sleep(0.05)

    threading.Thread(target=monitor, daemon=True).start()
    while True:
        f = int(L.last()[4])
        d = DIR_FASE.get(f, "sube")
        nxt = proxima(marcas, lista, d) if d != "cima" else None
        hint = ("Enter al cruzar %g" % nxt) if nxt is not None else "escribe la lectura"
        txt = input("  [%s] %s: " % (d, hint))
        row = L.last()                                   # instante de la tecla (reloj del ESP32)
        if done.is_set():
            break
        txt = txt.strip().lower().replace(",", ".")
        if txt == "q":
            L.send("EXAM STOP")
            continue
        if txt == "x":
            borr = [m for m in marcas if m["tipo"] != "cero"]
            if borr:
                marcas.remove(borr[-1])
                print("     borrada la marca %s %.0f mmHg" % (borr[-1]["dir"], borr[-1]["ref"]))
                guardar_marcas(marcas, path_marcas)
            continue
        f = int(row[4])
        if f not in DIR_FASE:
            print("     fuera del examen (fase %s), no se guarda." % FASES.get(f, f))
            continue
        d = DIR_FASE[f]
        if txt == "":
            ref = proxima(marcas, lista, d) if d != "cima" else None
            if ref is None:
                print("     escribe el valor que marca el manómetro.")
                continue
        else:
            try:
                ref = float(txt)
            except ValueError:
                print("     no es un número.")
                continue
            if not -5 <= ref <= 330:
                print("     fuera de rango (-5..330).")
                continue
        m = nueva_marca(L, marcas, "cruce" if d != "cima" else "estatico", d, ref, row)
        guardar_marcas(marcas, path_marcas)
        aviso = "   <-- ¿seguro? (x borra)" if abs(m["fw_tecla"] - ref) > 25 else ""
        print("     ok %s %g mmHg  (ESP32 en la tecla: %.1f)%s" % (d, ref, m["fw_tecla"], aviso))

    if L.failure:
        raise Abort(L.failure)
    capturar_cero(L, cal, marcas, par, "cero_fin")


def correr_escalones(L, cal, a, par, marcas, path_marcas):
    steps = parse_lista(a.pasos)
    plan = [("sube", s) for s in steps if s > 0]
    if not a.sin_bajada:
        plan += [("baja", s) for s in reversed(steps[:-1]) if s > 0]
    print("\nPlan: cero → %s → cero  (%d lecturas del manómetro)" %
          (" → ".join("%g" % s for _, s in plan), len(plan)))
    input("Manga/volumen y manómetro en T conectados. Presiona Enter para empezar... ")

    capturar_cero(L, cal, marcas, par, "cero_ini")
    guardar_marcas(marcas, path_marcas)
    for i, (d, tgt) in enumerate(plan, 1):
        L.label = "%s_%g" % (d, tgt)
        print("\n[%d/%d] %s a %g mmHg" % (i, len(plan), d, tgt))
        if not cal.go_to(L, a, tgt):
            print("   no quedó exacto en el escalón (no importa: vale la lectura del manómetro)")
        cal.settle(L, a)
        while True:
            txt = input("   Lectura del manómetro [mmHg] + Enter apenas la leas  (s = saltar, q = terminar): ")
            row = L.last()
            L.check()
            txt = txt.strip().lower().replace(",", ".")
            if txt in ("s", "q"):
                break
            try:
                ref = float(txt)
            except ValueError:
                print("   no es un número.")
                continue
            if not -5 <= ref <= 330:
                print("   fuera de rango (-5..330).")
                continue
            if abs(ref - tgt) > 40 and input("   %.1f está lejos de %g. ¿Seguro? [s/N] " % (ref, tgt)).strip().lower() != "s":
                continue
            m = nueva_marca(L, marcas, "estatico", d, ref, row)
            guardar_marcas(marcas, path_marcas)
            print("   ok (ESP32 %.1f mmHg)" % m["fw_tecla"])
            break
        if txt == "q":
            raise KeyboardInterrupt
    capturar_cero(L, cal, marcas, par, "cero_fin")


def correr(a):
    try:
        import calibracion as cal                      # valve, go_to, settle, wait (mismo banco)
    except ImportError as e:
        sys.exit("falta un módulo (%s): pip install pyserial numpy matplotlib" % e)
    aborts = (Abort, cal.Abort)

    lista = parse_lista(a.marcas if a.modo == "continuo" else a.pasos)
    if not lista or lista[0] < 0 or lista[-1] > 300:
        sys.exit("las marcas/escalones deben estar entre 0 y 300 mmHg")
    par = dict(PAR_DEF)
    for k in ("reaccion", "media_ventana", "prom", "lsb_mv", "tol_error", "tol_res"):
        if getattr(a, k) is not None:
            par[k] = getattr(a, k)
    if a.duty is None:
        a.duty = 50.0 if a.modo == "escalones" else None

    d = nueva_corrida(Path(a.salida) if a.salida else REPO / "ensayos" / "datos" / "VT-06")
    print("Corrida: %s" % d)
    L = Link(a.port, a.baud, d / "crudo.csv")
    marcas, lim0, meta = [], None, None
    try:
        t0 = time.time()
        while not (L.status and len(L.rows) > FS):
            if time.time() - t0 > 4:
                raise Abort("no llegan datos del ESP32 (¿puerto/baud correctos? ¿panel cerrado?)")
            time.sleep(0.05)
        st = dict(L.status)
        lim0 = st["lim"]
        if st["fault"] != "OK":
            print("Falla enclavada (%s), intento CLEAR..." % st["fault"])
            L.send("CLEAR")
            time.sleep(0.5)
        L.send("ALLOFF")
        L.send("VALVE SS 0 0 0")
        need = min(320.0, lista[-1] + 15)
        if lim0 < need:
            L.cmd("LIMIT %.0f" % need)
            print("Límite de sobrepresión subido temporalmente de %.0f a %.0f mmHg." % (lim0, need))
        time.sleep(0.4)
        L.failure = None

        meta = {"ensayo": "VT-06", "modo": a.modo, "inicio": datetime.now().isoformat(timespec="seconds"),
                "operador": a.operador, "referencia": a.referencia, "puerto": a.port,
                "firmware_previo": {"offset_mV": st["off"], "pendiente_mV_mmHg": st["slp"], "limite_mmHg": lim0,
                                    "valvula": "NA" if st.get("vno", 1) else "NC"},
                "marcas_mmHg" if a.modo == "continuo" else "pasos_mmHg": lista,
                "pendiente_mmHg_s": a.pendiente if a.modo == "continuo" else None,
                "duty_bomba_pct": a.duty if a.duty is not None else 35.0,
                "parametros": par}
        guardar_meta(meta, d)

        if a.modo == "continuo":
            correr_continuo(L, cal, a, par, marcas, d / "marcas.csv")
        else:
            correr_escalones(L, cal, a, par, marcas, d / "marcas.csv")
        meta["estado"] = "completa"
    except KeyboardInterrupt:
        print("\nInterrumpido por el usuario.")
        if meta:
            meta["estado"] = "interrumpida"
    except aborts as e:
        print("\nABORTADO: %s" % e)
        if meta:
            meta["estado"] = "abortada: %s" % e
    finally:
        L.send("ALLOFF")
        time.sleep(0.3)

    guardar_marcas(marcas, d / "marcas.csv")
    if meta:
        meta["fin"] = datetime.now().isoformat(timespec="seconds")
        guardar_meta(meta, d)
    L.flush()
    res = analizar(d, {}, mostrar=False) if len(marcas) >= 3 else None
    mostrar_ventana(bloquear=False)
    if res and 2 <= res["pendiente_mV_mmHg"] <= 30 and 0 <= res["offset_mV"] <= 3300:
        off, slp = res["offset_mV"], res["pendiente_mV_mmHg"]
        if input("\n¿Enviar al ESP32  CAL %.4f  y  OFFSET %.1f? [s/N] " % (slp, off)).strip().lower() == "s":
            try:
                L.cmd("CAL %.4f" % slp)
                L.cmd("OFFSET %.1f" % off)
                time.sleep(0.4)
                print("Listo: el ESP32 quedó con offset %.1f mV · %.4f mV/mmHg" %
                      (L.status.get("off", 0), L.status.get("slp", 0)))
                meta["firmware_nuevo"] = {"offset_mV": off, "pendiente_mV_mmHg": slp}
                guardar_meta(meta, d)
            except aborts as e:
                print("No se pudo: %s" % e)
    if lim0 is not None:
        L.send("LIMIT %.0f" % lim0)
        time.sleep(0.2)
    L.close()
    if res:
        mostrar_ventana()


# --------------------------------------------------------------------------
# Análisis (también offline con --analizar)
# --------------------------------------------------------------------------
def cargar_crudo(path):
    with open(path, newline="") as f:
        r = csv.reader(f)
        head = next(r)
        i = [head.index(k) for k in ("t_s", "mmHg_fw", "dc_mV", "fase")]
        rows = []
        for row in r:
            try:
                rows.append([float(row[k]) for k in i])
            except (ValueError, IndexError):
                pass
    x = np.array(rows, float).reshape(-1, 4)
    return x[:, 0], x[:, 1], x[:, 2], x[:, 3]


def cargar_marcas(path):
    with open(path, newline="") as f:
        return [{"n": int(r["n"]), "tipo": r["tipo"], "dir": r["dir"], "ref": float(r["ref_mmHg"]),
                 "t_esp": float(r["t_esp_s"]), "fw_tecla": float(r["mmHg_fw_tecla"])} for r in csv.DictReader(f)]


def evaluar(m, T, P, V, par):
    """DC y presión del firmware asociadas a una marca."""
    nan = float("nan")
    if m["tipo"] == "cruce":
        tc = m["t_esp"] - par["reaccion"]
        h = par["media_ventana"]
        sel = (T >= tc - h) & (T <= tc + h)
        if sel.sum() < 0.5 * 2 * h * FS:
            return None
        cv = np.polyfit(T[sel] - tc, V[sel], 1)
        cp = np.polyfit(T[sel] - tc, P[sel], 1)
        return {"dc_mV": cv[1], "fw_mmHg": cp[1], "pend_mmHg_s": cp[0], "sigma_mV": nan,
                "t_eval": tc, "t_ini": tc - h, "t_fin": tc + h}
    w = par["ventana_cero"] if m["tipo"] == "cero" else par["prom"]
    t = m["t_esp"]
    sel = (T > t - w) & (T <= t)
    if sel.sum() < 0.5 * w * FS:
        return None
    tt = T[sel] - t
    cv = np.polyfit(tt, V[sel], 1)
    sig = float(np.std(V[sel] - np.polyval(cv, tt), ddof=2))
    return {"dc_mV": float(V[sel].mean()), "fw_mmHg": float(P[sel].mean()),
            "pend_mmHg_s": float(np.polyfit(tt, P[sel], 1)[0]), "sigma_mV": sig,
            "t_eval": t - w / 2, "t_ini": t - w, "t_fin": t}


def analizar(d, over, mostrar=True):
    d = Path(d)
    meta = json.loads((d / "meta.json").read_text(encoding="utf-8")) if (d / "meta.json").exists() else {}
    par = dict(PAR_DEF)
    par.update(meta.get("parametros", {}))
    par.update({k: v for k, v in over.items() if v is not None})
    T, P, V, F = cargar_crudo(d / "crudo.csv")
    marcas = cargar_marcas(d / "marcas.csv")
    pares = []
    for m in marcas:
        e = evaluar(m, T, P, V, par)
        if e is None:
            print("  marca %d (%s %g) sin datos suficientes en su ventana, se omite" % (m["n"], m["dir"], m["ref"]))
            continue
        e.update(m)
        pares.append(e)
    if len(pares) < 3 or np.ptp([p["ref"] for p in pares]) < 50:
        print("Muy pocos pares para ajustar (%d)." % len(pares))
        return None

    R = np.array([p["ref"] for p in pares])
    Vd = np.array([p["dc_mV"] for p in pares])
    b, a0 = np.polyfit(R, Vd, 1)
    err = (Vd - a0) / b - R                         # presión calibrada - manómetro
    err_fw = np.array([p["fw_mmHg"] for p in pares]) - R
    r2 = 1 - np.sum((Vd - a0 - b * R) ** 2) / np.sum((Vd - Vd.mean()) ** 2)
    c2 = np.polyfit(R, Vd, 2)
    curv = c2[0] * (np.ptp(R) / 2) ** 2 / b
    for p, e, ef in zip(pares, err, err_fw):
        p["err"], p["err_fw"] = float(e), float(ef)

    est = [p for p in pares if p["tipo"] in ("cero", "estatico")]
    sig_mm = np.array([p["sigma_mV"] for p in est]) / b
    res_lsb = par["lsb_mv"] / b
    res_ruido = float(sig_mm.max()) if len(sig_mm) else float("nan")
    resol = max(res_lsb, res_ruido) if len(sig_mm) else res_lsb

    lo, hi = par["rango"]
    cubre = R.min() <= lo + 5 and R.max() >= hi - 10
    crit = {
        "error_max": {"valor": float(np.abs(err).max()), "limite": par["tol_error"],
                      "pasa": bool(np.abs(err).max() <= par["tol_error"] and cubre)},
        "resolucion_dc": {"valor": float(resol), "limite": par["tol_res"], "pasa": bool(resol <= par["tol_res"])},
    }
    pasa = all(c["pasa"] for c in crit.values())

    out = ["=" * 78,
           "VT-06 · Calibración del sensor de presión contra manómetro    %s" % d.name,
           "  modo %s · %s · operador: %s · referencia: %s" % (meta.get("modo", "?"), meta.get("inicio", "?"),
                                                               meta.get("operador") or "-", meta.get("referencia") or "-"),
           "  %d pares (%d en rampa, %d estáticos), %.0f a %.0f mmHg %s" %
           (len(pares), sum(p["tipo"] == "cruce" for p in pares), len(est), R.min(), R.max(),
            "" if cubre else "  <-- NO cubre %g-%g mmHg" % (lo, hi)),
           "",
           "RECTA DE AJUSTE   DC [mV] = %.2f + %.4f · P [mmHg]     R² = %.6f" % (a0, b, r2),
           "  P [mmHg] = (DC - %.2f) / %.4f      1 mmHg = %.3f mV" % (a0, b, b),
           "  firmware antes del ensayo: offset %.1f mV · %.4f mV/mmHg" %
           (meta.get("firmware_previo", {}).get("offset_mV", float("nan")),
            meta.get("firmware_previo", {}).get("pendiente_mV_mmHg", float("nan"))),
           "  curvatura (ajuste cuadrático) a media escala: %+.2f mmHg" % curv,
           "",
           "ERROR TRAS EL AJUSTE (P calibrada - manómetro)",
           "  máx |e| %.2f mmHg · media %+.2f · media |e| %.2f · desv. est. %.2f · RMS %.2f" %
           (np.abs(err).max(), err.mean(), np.abs(err).mean(), err.std(ddof=1), np.sqrt(np.mean(err ** 2))),
           "  (con la conversión previa del firmware: máx |e| %.1f mmHg, media %+.1f)" %
           (np.abs(err_fw).max(), err_fw.mean())]
    if meta.get("modo") == "continuo" or any(p["tipo"] == "cruce" for p in pares):
        up = {round(p["ref"]): p for p in pares if p["dir"] == "sube"}
        dn = {round(p["ref"]): p for p in pares if p["dir"] == "baja"}
        com = sorted(set(up) & set(dn))
        out.append("  tiempo de reacción supuesto %.2f s, recta local ±%.2f s" % (par["reaccion"], par["media_ventana"]))
        vs = [abs(p["pend_mmHg_s"]) for p in up.values()]
        vb = [abs(p["pend_mmHg_s"]) for p in dn.values()]
        if vs or vb:
            out.append("  tasa en las marcas: inflado %.1f mmHg/s · desinflado %.2f ± %.2f mmHg/s" %
                       (np.mean(vs) if vs else float("nan"), np.mean(vb) if vb else float("nan"),
                        np.std(vb) if vb else float("nan")))
        if com:
            h = np.array([up[k]["err"] - dn[k]["err"] for k in com])
            out.append("  histéresis subida - bajada: media %+.2f mmHg, máx %+.2f mmHg en %d mmHg" %
                       (h.mean(), h[np.argmax(np.abs(h))], com[int(np.argmax(np.abs(h)))]))
            if vs and vb:
                dt = h.mean() / (np.mean(vs) + np.mean(vb))
                out.append("  si toda la histéresis fuera reacción del operador: --reaccion %.2f s" % (par["reaccion"] + dt))
    z = [p for p in pares if p["tipo"] == "cero"]
    if len(z) >= 2:
        out.append("  deriva del cero inicio → fin: %+.2f mmHg" % ((z[-1]["dc_mV"] - z[0]["dc_mV"]) / b))
    out += ["",
            "RESOLUCIÓN DC",
            "  1 LSB del ADC = %.2f mV = %.3f mmHg" % (par["lsb_mv"], res_lsb),
            "  ruido σ en tramos estáticos: mediana %.3f mmHg · peor %.3f mmHg (%d tramos)" %
            (np.median(sig_mm) if len(sig_mm) else float("nan"), res_ruido, len(sig_mm)),
            "",
            "CRITERIOS"]
    out.append("  %-46s %7.2f ≤ %-5g mmHg  %s" % ("error tras ajuste en %g-%g mmHg (PRS-3)" % (lo, hi),
               crit["error_max"]["valor"], par["tol_error"], "PASA" if crit["error_max"]["pasa"] else "NO PASA"))
    out.append("  %-46s %7.3f ≤ %-5g mmHg  %s" % ("resolución DC (PRS-2)", resol, par["tol_res"],
               "PASA" if crit["resolucion_dc"]["pasa"] else "NO PASA"))
    out.append("  (informativo PRSS-03: media %+.2f mmHg, desv. est. %.2f mmHg)" % (err.mean(), err.std(ddof=1)))
    out.append("  RESULTADO VT-06: %s" % ("PASA" if pasa else "NO PASA"))
    if V.max() > 2900:
        out.append("  OJO: hay DC sobre 2.9 V; el ADC del ESP32 a 11 dB pierde linealidad cerca de 3.1 V.")
    out += ["", "  %-4s %-6s %7s %9s %9s %9s %8s %8s" %
            ("n", "dir", "ref", "DC [mV]", "e [mmHg]", "e_fw", "σ[mmHg]", "dP/dt")]
    for p in pares:
        out.append("  %-4d %-6s %7.1f %9.1f %+9.2f %+9.1f %8s %+8.2f" % (
            p["n"], p["dir"], p["ref"], p["dc_mV"], p["err"], p["err_fw"],
            "" if np.isnan(p["sigma_mV"]) else "%.3f" % (p["sigma_mV"] / b), p["pend_mmHg_s"]))
    out.append("=" * 78)
    txt = "\n".join(out)
    print(txt)
    (d / "resumen.txt").write_text(txt + "\n", encoding="utf-8")

    keys = ["n", "tipo", "dir", "ref", "dc_mV", "fw_mmHg", "err", "err_fw", "sigma_mV", "pend_mmHg_s",
            "t_esp", "t_eval", "t_ini", "t_fin"]
    with open(d / "pares.csv", "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["n", "tipo", "dir", "ref_mmHg", "dc_mV", "mmHg_fw", "error_cal_mmHg", "error_fw_mmHg",
                    "sigma_dc_mV", "pend_mmHg_s", "t_tecla_s", "t_eval_s", "t_ini_s", "t_fin_s"])
        for p in pares:
            w.writerow([p[k] if isinstance(p[k], (int, str)) else ("" if np.isnan(p[k]) else "%.4f" % p[k])
                        for k in keys])
    res = {"offset_mV": float(a0), "pendiente_mV_mmHg": float(b), "r2": float(r2), "n_pares": len(pares),
           "error_mmHg": {"max_abs": float(np.abs(err).max()), "media": float(err.mean()),
                          "media_abs": float(np.abs(err).mean()), "desv_est": float(err.std(ddof=1)),
                          "rms": float(np.sqrt(np.mean(err ** 2)))},
           "resolucion_mmHg": {"lsb": float(res_lsb), "ruido_peor": res_ruido, "efectiva": float(resol)},
           "cubre_rango": bool(cubre), "criterios": crit, "pasa": pasa, "parametros": par}
    (d / "ajuste.json").write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")

    graficar(d, T, V, pares, a0, b, r2, par, sig_mm, res_lsb, pasa)
    print("Archivos en %s: pares.csv, ajuste.json, resumen.txt, vt06.png" % d)
    if mostrar:
        mostrar_ventana()
    return res


ESTILO = {"cero": ("s", "k"), "estatico": ("o", "#1f4e9c"), "sube": ("^", "#2e7d32"),
          "baja": ("v", "#c62828"), "cima": ("D", "#6a1b9a")}


def estilo(p):
    return ESTILO["cero"] if p["tipo"] == "cero" else ESTILO["estatico"] if p["tipo"] == "estatico" and \
        p["dir"] in ("sube", "baja") else ESTILO[p["dir"]]


def graficar(d, T, V, pares, a0, b, r2, par, sig_mm, res_lsb, pasa):
    try:
        import matplotlib
        import matplotlib.pyplot as plt
    except ImportError:
        print("(sin gráfico: falta matplotlib)")
        return
    fig, ax = plt.subplots(2, 2, figsize=(13, 8))
    fig.suptitle("VT-06 · %s · %s" % (d.name, "PASA" if pasa else "NO PASA"))
    t0 = T[0]
    a = ax[0, 0]
    a.plot(T - t0, (V - a0) / b, color="#888", lw=0.6, label="sensor calibrado")
    for p in pares:
        mk, c = estilo(p)
        a.axvspan(p["t_ini"] - t0, p["t_fin"] - t0, color=c, alpha=0.12, lw=0)
        a.plot(p["t_eval"] - t0, p["ref"], mk, color=c, ms=5)
    a.set_xlabel("t [s] (reloj del ESP32)")
    a.set_ylabel("presión [mmHg]")
    a.set_title("Señal cruda y marcas del manómetro", fontsize=10)
    a.grid(alpha=0.3)

    R = np.array([p["ref"] for p in pares])
    a = ax[0, 1]
    xx = np.linspace(0, R.max() * 1.03, 50)
    a.plot(xx, a0 + b * xx, "-", color="#1f4e9c", lw=1, label="%.1f + %.4f·P  (R²=%.5f)" % (a0, b, r2))
    vistos = set()
    for p in pares:
        mk, c = estilo(p)
        lab = p["dir"] if p["tipo"] != "estatico" or p["dir"] == "cima" else "estático"
        a.plot(p["ref"], p["dc_mV"], mk, color=c, ms=5, label=None if lab in vistos else lab)
        vistos.add(lab)
    a.set_xlabel("manómetro [mmHg]")
    a.set_ylabel("DC [mV]")
    a.set_title("Pares (ADC, manómetro) y recta de ajuste", fontsize=10)
    a.legend(fontsize=8, loc="upper left")
    a.grid(alpha=0.3)

    a = ax[1, 0]
    tol = par["tol_error"]
    a.axhspan(-tol, tol, color="#2e7d32", alpha=0.08)
    a.axhline(0, color="#555", lw=0.8)
    for s in (-tol, tol):
        a.axhline(s, color="#2e7d32", lw=0.8, ls="--")
    for p in pares:
        mk, c = estilo(p)
        a.plot(p["ref"], p["err"], mk, color=c, ms=5)
    a.set_xlabel("manómetro [mmHg]")
    a.set_ylabel("error tras ajuste [mmHg]")
    a.set_title("Residuos (criterio ±%g mmHg)" % tol, fontsize=10)
    a.grid(alpha=0.3)

    a = ax[1, 1]
    est = [p for p in pares if p["tipo"] in ("cero", "estatico")]
    for p, s in zip(est, sig_mm):
        mk, c = estilo(p)
        a.plot(p["ref"], s, mk, color=c, ms=5)
    a.axhline(par["tol_res"], color="#c62828", lw=0.8, ls="--", label="criterio %g mmHg" % par["tol_res"])
    a.axhline(res_lsb, color="#555", lw=0.8, ls=":", label="1 LSB = %.3f mmHg" % res_lsb)
    a.set_ylim(0, max(par["tol_res"] * 1.3, float(np.max(sig_mm)) * 1.2 if len(sig_mm) else 0))
    a.set_xlabel("manómetro [mmHg]")
    a.set_ylabel("ruido σ de la DC [mmHg]")
    a.set_title("Resolución en tramos estáticos", fontsize=10)
    a.legend(fontsize=8)
    a.grid(alpha=0.3)
    fig.tight_layout()
    fig.savefig(d / "vt06.png", dpi=130)


def mostrar_ventana(bloquear=True):
    try:
        import matplotlib
        import matplotlib.pyplot as plt
        if plt.get_fignums() and matplotlib.get_backend().lower() != "agg":
            if bloquear:
                print("Cierra la ventana del gráfico para terminar.")
                plt.show()
            else:
                plt.show(block=False)
                plt.pause(0.5)
    except Exception:
        pass


# --------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser(description="VT-06: calibración del sensor de presión contra manómetro")
    ap.add_argument("--port", help="puerto del ESP32 (COM5, /dev/ttyUSB0)")
    ap.add_argument("--baud", type=int, default=460800)
    ap.add_argument("--analizar", metavar="DIR", help="solo reanaliza una corrida guardada (no usa el ESP32)")
    ap.add_argument("--modo", choices=("continuo", "escalones"), default="continuo")
    ap.add_argument("--salida", help="carpeta base de las corridas (por defecto ensayos/datos/VT-06)")
    ap.add_argument("--operador", default="", help="quién ejecuta el ensayo (queda en meta.json)")
    ap.add_argument("--referencia", default="", help="manómetro usado: modelo, rango, exactitud")
    g = ap.add_argument_group("modo continuo")
    g.add_argument("--marcas", default="20:300:20", help="valores de la aguja a marcar (inicio:fin:paso o lista)")
    g.add_argument("--pendiente", type=float, default=-3.0, help="tasa de desinflado del PID [mmHg/s, negativa]")
    g.add_argument("--espera", type=float, default=4.0, help="espera en el tope antes de desinflar [s]")
    g = ap.add_argument_group("modo escalones")
    g.add_argument("--pasos", default="0:300:25", help="escalones [mmHg] (inicio:fin:paso o lista)")
    g.add_argument("--sin-bajada", action="store_true", help="no repetir los escalones bajando")
    g.add_argument("--apertura", type=float, default=40, help="apertura de válvula al bajar de escalón [%%]")
    g.add_argument("--tol", type=float, default=3.0, help="tolerancia para llegar al escalón [mmHg]")
    g.add_argument("--adelanto", type=float, default=1.5, help="apaga la bomba este tanto antes [mmHg]")
    g.add_argument("--asentar", type=float, default=5.0, help="espera mínima tras llegar [s]")
    g.add_argument("--deriva-max", type=float, default=0.3, help="deriva aceptable para leer [mmHg/s]")
    ap.add_argument("--duty", type=float, help="duty de la bomba [%%] (por defecto 35 continuo, 50 escalones)")
    g = ap.add_argument_group("análisis (por defecto, los guardados en meta.json)")
    g.add_argument("--reaccion", type=float, help="tiempo de reacción del operador [s] (%.2f)" % PAR_DEF["reaccion"])
    g.add_argument("--media-ventana", type=float, help="semiancho de la recta local [s] (%.2f)" % PAR_DEF["media_ventana"])
    g.add_argument("--prom", type=float, help="segundos promediados en tramos estáticos (%.1f)" % PAR_DEF["prom"])
    g.add_argument("--lsb-mv", type=float, help="1 LSB del ADC [mV] (%.2f)" % PAR_DEF["lsb_mv"])
    g.add_argument("--tol-error", type=float, help="criterio de error [mmHg] (%g)" % PAR_DEF["tol_error"])
    g.add_argument("--tol-res", type=float, help="criterio de resolución [mmHg] (%g)" % PAR_DEF["tol_res"])
    a = ap.parse_args()
    try:                                   # consola cp1252 redirigida: que σ, ≤, ² no aborten la corrida
        sys.stdout.reconfigure(errors="replace")
    except AttributeError:
        pass

    if a.pendiente >= -0.05:
        sys.exit("--pendiente debe ser negativa (p. ej. -3)")
    if a.analizar:
        over = {k: getattr(a, k) for k in ("reaccion", "media_ventana", "prom", "lsb_mv", "tol_error", "tol_res")}
        if analizar(a.analizar, over) is None:
            sys.exit(1)
        return
    if not a.port:
        ap.error("falta --port (o usa --analizar DIR)")
    correr(a)


if __name__ == "__main__":
    main()
