#!/usr/bin/env python3
"""
log_serial.py - Guarda TODO lo que sale por el puerto serie del Holter (diag.c), tal cual.

Cada linea recibida se escribe con la hora del PC al inicio:

    2026-09-30T14:03:07.412<TAB>D,123450,8123,8130,...

No interpreta ni procesa nada. Ademas inserta lineas propias del PC (empiezan con "#PC"):
    #PC,open,<puerto>        puerto abierto
    #PC,lost,<motivo>        el puerto desaparecio (USB desconectado / reinicio del MCU)
    #PC,mark,<n>[,texto]     marcador manual: presionar ENTER (opcionalmente escribir un texto antes)
    #PC,close                cierre normal (Ctrl+C)

El COM se reabre solo cuando vuelve a aparecer (un USB que se reconecta suele indicar un reinicio).

ARCHIVO POR SESION (automatico, sin marcadores): ademas del log completo (holter_diag_*.log), cada monitoreo
se guarda aparte en sesion_<fecha>_<hora>[_s<id>].log, desde el INICIO hasta el FIN, con --pre s antes y
--post s despues (por defecto 10 y 5). Reconoce el inicio y el fin en:
    - serial del Nodo:  "#SES,start,<id>[,late]" / "#SES,stop,<id>"   (firmware del Nodo con session_mark.h)
    - serial del MCU:   "Inicio del monitoreo" / "Parada del monitoreo", "Apagado Seguro", "Inicio cancelado/abortado"
Un corte del USB o del BLE a mitad de sesion NO cierra el archivo; Ctrl+C lo cierra con "#PC,close,sin_fin".
Ese archivo es el que se pasa a validacion/informe.py --nodo. Desactivar con --sin-sesion.

Uso:   pip install pyserial
       python log_serial.py COM5            (Windows)
       python log_serial.py /dev/ttyACM0    (Linux)
       python log_serial.py COM5 --out C:\\pruebas\\logs
"""
import argparse
import collections
import datetime as dt
import os
import re
import sys
import threading
import time

import serial  # pyserial


def now_s():
    return dt.datetime.now().isoformat(timespec="milliseconds")


class Writer:
    def __init__(self, path):
        self.f = open(path, "w", encoding="utf-8", newline="\n")
        self.lock = threading.Lock()
        self.last_flush = time.monotonic()

    def line(self, text, ts=None):
        with self.lock:
            self.f.write(f"{ts or now_s()}\t{text}\n")
            if time.monotonic() - self.last_flush >= 1.0:
                self.f.flush()
                self.last_flush = time.monotonic()

    def close(self):
        with self.lock:
            self.f.flush()
            self.f.close()


# Inicio / fin del monitoreo (ver docstring). Grupo "id" = numero de sesion de la SD (solo el Nodo lo da).
_START = re.compile(r"^#SES,start,(?P<id>\d+)(?P<late>,late)?\s*$|session: Inicio del monitoreo")
_STOP = re.compile(r"^#SES,stop,(?P<id>\d+)\s*$|session: (?:Parada del monitoreo|Apagado Seguro|Inicio (?:cancelado|abortado))")


class SessionSplitter:
    """Copia a un archivo propio las lineas de cada monitoreo (con pre y post). Se alimenta con TODAS las lineas."""

    def __init__(self, out_dir, pre_s, post_s):
        self.out_dir = out_dir
        self.pre_s = pre_s
        self.post_s = post_s
        self.lock = threading.Lock()
        self.ring = collections.deque()      # (t_mono, ts, text) de los ultimos pre_s segundos
        self.f = None
        self.path = None
        self.sid = None
        self.close_at = None                 # monotonic del cierre pendiente (post-roll)
        self.files = []

    def _open(self, sid):
        name = "sesion_" + dt.datetime.now().strftime("%Y%m%d_%H%M%S") + (f"_s{sid}" if sid else "") + ".log"
        self.path = os.path.join(self.out_dir, name)
        self.f = open(self.path, "w", encoding="utf-8", newline="\n")
        self.sid = sid
        self.close_at = None
        for _, ts, text in self.ring:        # lo previo al inicio (el primer ECG puede llegar antes de la marca)
            self.f.write(f"{ts}\t{text}\n")
        self.files.append(self.path)
        print(f"[{now_s()}] INICIO de monitoreo detectado -> {self.path}", flush=True)

    def _close(self, why):
        if self.f is None:
            return
        self.f.write(f"{now_s()}\t#PC,close,{why}\n")
        self.f.close()
        print(f"[{now_s()}] FIN de monitoreo ({why}) -> guardado {self.path}", flush=True)
        self.f = None
        self.sid = None
        self.close_at = None

    def line(self, text, ts):
        t = time.monotonic()
        with self.lock:
            m_start = _START.search(text)
            m_stop = None if m_start else _STOP.search(text)
            if m_start:
                sid = m_start.group("id")
                same = self.f is not None and (sid is None or self.sid is None or sid == self.sid)
                if self.f is not None and not same:
                    self._close("sesion_nueva")
                if self.f is None:
                    self._open(sid)
                else:
                    self.close_at = None     # misma sesion (p. ej. "late" tras reiniciar el Nodo): se sigue
                    if sid and not self.sid:
                        self.sid = sid
            if self.f is not None:
                self.f.write(f"{ts}\t{text}\n")
                if m_stop and self.close_at is None:
                    self.close_at = t + self.post_s
            self.ring.append((t, ts, text))
            while self.ring and t - self.ring[0][0] > self.pre_s:
                self.ring.popleft()

    def tick(self):
        with self.lock:
            if self.f is not None:
                self.f.flush()
                if self.close_at is not None and time.monotonic() >= self.close_at:
                    self._close("fin")

    def close(self):
        with self.lock:
            self._close("sin_fin" if self.close_at is None else "fin")


class Tee:
    """Mismo interfaz que Writer: escribe en el log completo y, si corresponde, en el de la sesion."""

    def __init__(self, full, split):
        self.full = full
        self.split = split

    def line(self, text, ts=None):
        ts = ts or now_s()
        self.full.line(text, ts)
        if self.split is not None:
            self.split.line(text, ts)


def marker_thread(w, state):
    # ENTER = marcador; si se escribe texto antes del ENTER, se guarda como etiqueta.
    while True:
        try:
            txt = input()
        except EOFError:
            return
        state["n"] += 1
        label = txt.strip().replace("\t", " ")
        w.line(f"#PC,mark,{state['n']}" + (f",{label}" if label else ""))
        print(f"  marcador {state['n']} insertado", flush=True)


def main():
    ap = argparse.ArgumentParser(description="Guarda el log del puerto serie del Holter")
    ap.add_argument("port", help="COMx o /dev/ttyACMx")
    ap.add_argument("--baud", type=int, default=115200, help="ignorado por USB CDC (default 115200)")
    ap.add_argument("--out", default="logs", help="carpeta de salida (default ./logs)")
    ap.add_argument("--pre", type=float, default=10.0, help="segundos previos al inicio que entran al archivo de sesion")
    ap.add_argument("--post", type=float, default=5.0, help="segundos posteriores al fin que entran al archivo de sesion")
    ap.add_argument("--sin-sesion", action="store_true", help="no crear archivos por sesion (solo el log completo)")
    a = ap.parse_args()

    os.makedirs(a.out, exist_ok=True)
    path = os.path.join(a.out, "holter_diag_" + dt.datetime.now().strftime("%Y%m%d_%H%M%S") + ".log")
    full = Writer(path)
    split = None if a.sin_sesion else SessionSplitter(a.out, a.pre, a.post)
    w = Tee(full, split)
    state = {"n": 0}
    threading.Thread(target=marker_thread, args=(w, state), daemon=True).start()
    print(f"Guardando en {path}\nENTER = marcador (puede escribir una etiqueta antes). Ctrl+C = salir.", flush=True)
    if split is not None:
        print("Cada monitoreo (Iniciar -> Detener) se guarda tambien aparte como sesion_*.log, sin marcadores.", flush=True)

    ser = None
    buf = bytearray()
    nbytes = 0
    t_stat = time.monotonic()
    try:
        while True:
            if split is not None:
                split.tick()
            if ser is None:
                try:
                    ser = serial.Serial(a.port, a.baud, timeout=0.2)
                    try:
                        ser.dtr = True  # el CDC-ACM de Zephyr transmite solo con DTR activo
                    except Exception:
                        pass
                    buf.clear()
                    w.line(f"#PC,open,{a.port}")
                    print(f"[{now_s()}] puerto {a.port} abierto", flush=True)
                except (serial.SerialException, OSError):
                    time.sleep(0.5)
                    continue
            try:
                data = ser.read(max(1, ser.in_waiting))
            except (serial.SerialException, OSError) as e:
                w.line(f"#PC,lost,{type(e).__name__}")
                print(f"[{now_s()}] puerto perdido, reintentando...", flush=True)
                try:
                    ser.close()
                except Exception:
                    pass
                ser = None
                continue
            if not data:
                continue
            ts = now_s()
            nbytes += len(data)
            buf.extend(data)
            while True:
                i = buf.find(b"\n")
                if i < 0:
                    break
                raw = bytes(buf[:i]).rstrip(b"\r")
                del buf[: i + 1]
                w.line(raw.decode("utf-8", errors="replace"), ts)
            if len(buf) > 65536:  # sin saltos de linea: no crecer sin limite
                w.line(buf.decode("utf-8", errors="replace"), ts)
                buf.clear()
            if time.monotonic() - t_stat >= 5.0:
                print(f"[{now_s()}] {nbytes / (time.monotonic() - t_stat) / 1024:.2f} KB/s", flush=True)
                nbytes = 0
                t_stat = time.monotonic()
    except KeyboardInterrupt:
        pass
    finally:
        full.line("#PC,close")
        full.close()
        if split is not None:
            split.close()
        if ser is not None:
            ser.close()
        print(f"\nLog guardado en {path}")
        if split is not None:
            if split.files:
                print("Sesiones:\n  " + "\n  ".join(split.files))
            else:
                print("No se detecto ningun inicio de monitoreo (#SES / 'Inicio del monitoreo') en este log.")


if __name__ == "__main__":
    sys.exit(main())
