#!/usr/bin/env python3
"""Panel del banco de pruebas de presión (ESP32 por serial).

Requisitos:  pip install -r requirements.txt     (pyserial, matplotlib, numpy, scipy)
Uso:         python panel_presion.py [--port COM5] [--baud 460800]

Pestañas:  Manual (bomba y válvula por separado) y Examen (inflar -> esperar -> desinflar,
           con PID de pendiente en el ESP32). Al terminar un examen calcula PAS / PAD / PAM por
           oscilometría sobre el desinflado (ver oscilometria.py).
"""
import argparse
import collections
import csv
import itertools
import queue
import threading
import time
import tkinter as tk
from datetime import datetime
from tkinter import messagebox, ttk

import matplotlib
matplotlib.use("TkAgg")
import numpy as np
import serial
import serial.tools.list_ports
from matplotlib.backends.backend_tkagg import FigureCanvasTkAgg
from matplotlib.figure import Figure
from scipy import signal

import oscilometria

SAMPLE_HZ = 200
MAX_WINDOW_S = 180
HIST = MAX_WINDOW_S * SAMPLE_HZ + 1000

S_FIELDS = ["fault", "vno",
            "p_en", "p_tgt", "p_phys", "p_hz", "p_ss", "p_ss0", "p_ssms", "p_inv",
            "v_en", "v_tgt", "v_phys", "v_hz", "v_ss", "v_ss0", "v_ssms", "v_inv",
            "off", "slp", "lim", "wdt"]
PHASE_ES = {"IDLE": "EN REPOSO", "INFLATE": "INFLANDO", "HOLD": "ESPERA",
            "DEFLATE": "DESINFLANDO", "DONE": "FINALIZADO", "ABORT": "ABORTADO"}
ACTIVE = ("INFLATE", "HOLD", "DEFLATE")
C_OFF, C_ON = "#cfd8dc", "#2e7d32"


def num(s, lo, hi, default):
    try:
        return min(max(float(str(s).replace(",", ".")), lo), hi)
    except ValueError:
        return default


# --------------------------------------------------------------------------
# Filtros en línea (causales). Se pueden re-aplicar a todo el historial.
# --------------------------------------------------------------------------
class StreamFilter:
    KINDS = ["Ninguno", "Media móvil", "Pasa-bajos", "Pasa-altos", "Pasa-banda"]

    def __init__(self, fs):
        self.fs = fs
        self.kind, self.p1, self.p2 = "Ninguno", 0.0, 0.0
        self.fir = self.sos = self.zi = None

    def configure(self, kind, p1, p2):
        """Devuelve None si quedó bien, o un texto con el error (y no cambia nada)."""
        fir = sos = None
        nyq = self.fs / 2.0
        try:
            if kind == "Ninguno":
                pass
            elif kind == "Media móvil":
                n = int(round(p1 * 1e-3 * self.fs))
                if n < 1 or n > 4000:
                    return "ventana de media móvil fuera de rango (5 ms a 20 s)"
                fir = np.ones(n) / n if n > 1 else None
            elif kind in ("Pasa-bajos", "Pasa-altos"):
                if not 0 < p1 < nyq:
                    return "fc debe estar entre 0 y %.0f Hz" % nyq
                sos = signal.butter(2, p1, "low" if kind == "Pasa-bajos" else "high", fs=self.fs, output="sos")
            elif kind == "Pasa-banda":
                if not 0 < p1 < p2 < nyq:
                    return "se requiere 0 < f baja < f alta < %.0f Hz" % nyq
                sos = signal.butter(2, [p1, p2], "band", fs=self.fs, output="sos")
            else:
                return "filtro desconocido"
        except ValueError as e:
            return str(e)
        self.kind, self.p1, self.p2 = kind, p1, p2
        self.fir, self.sos, self.zi = fir, sos, None
        return None

    def reset(self):
        self.zi = None

    def process(self, x):
        x = np.asarray(x, float)
        if self.fir is None and self.sos is None:
            return x.copy()
        if self.zi is None:                      # arranque sin transitorio: estado de régimen en x[0]
            if self.fir is not None:
                self.zi = signal.lfilter_zi(self.fir, [1.0]) * x[0]
            else:
                self.zi = signal.sosfilt_zi(self.sos) * x[0]
        if self.fir is not None:
            y, self.zi = signal.lfilter(self.fir, [1.0], x, zi=self.zi)
        else:
            y, self.zi = signal.sosfilt(self.sos, x, zi=self.zi)
        return y


def rolling_slope(x, n, fs):
    """Pendiente (unidad/s) de la recta de mínimos cuadrados sobre las últimas n muestras.
    Devuelve len(x)-n+1 valores (ventanas completas)."""
    k = np.arange(n) - (n - 1) / 2.0
    return np.convolve(x, k[::-1], mode="valid") * fs / np.sum(k * k)


class FilterBar(ttk.Frame):
    HINTS = {"Ninguno": ("", ""), "Media móvil": ("ventana [ms]", ""), "Pasa-bajos": ("fc [Hz]", ""),
             "Pasa-altos": ("fc [Hz]", ""), "Pasa-banda": ("f baja [Hz]", "f alta [Hz]")}
    DEFAULTS = {"Media móvil": ("100", ""), "Pasa-bajos": ("5", ""), "Pasa-altos": ("0.3", ""),
                "Pasa-banda": ("0.5", "8")}

    def __init__(self, master, title, on_change):
        super().__init__(master)
        self.on_change = on_change
        self.kind = tk.StringVar(value="Ninguno")
        self.p1 = tk.StringVar()
        self.p2 = tk.StringVar()
        self.l1 = tk.StringVar()
        self.l2 = tk.StringVar()
        ttk.Label(self, text=title, font=("Helvetica", 9, "bold")).pack(side="left", padx=(0, 4))
        cb = ttk.Combobox(self, textvariable=self.kind, values=StreamFilter.KINDS, width=11, state="readonly")
        cb.pack(side="left")
        cb.bind("<<ComboboxSelected>>", self._kind_changed)
        ttk.Label(self, textvariable=self.l1).pack(side="left", padx=(6, 1))
        e1 = ttk.Entry(self, textvariable=self.p1, width=6)
        e1.pack(side="left")
        ttk.Label(self, textvariable=self.l2).pack(side="left", padx=(6, 1))
        e2 = ttk.Entry(self, textvariable=self.p2, width=6)
        e2.pack(side="left")
        for e in (e1, e2):
            e.bind("<Return>", lambda ev: self.apply())
            e.bind("<FocusOut>", lambda ev: self.apply())

    def _kind_changed(self, _=None):
        k = self.kind.get()
        d = self.DEFAULTS.get(k, ("", ""))
        self.p1.set(d[0])
        self.p2.set(d[1])
        self.l1.set(self.HINTS[k][0])
        self.l2.set(self.HINTS[k][1])
        self.apply()

    def apply(self):
        k = self.kind.get()
        self.on_change(k, num(self.p1.get(), 0, 1e6, 0.0), num(self.p2.get(), 0, 1e6, 0.0))


# --------------------------------------------------------------------------
# Panel de un actuador (pestaña Manual)
# --------------------------------------------------------------------------
class ActPanel(ttk.LabelFrame):
    def __init__(self, master, app, title, cmd, hz0, ss0):
        super().__init__(master, text=title, padding=6)
        self.app, self.cmd = app, cmd
        self.en = False
        self.duty = tk.DoubleVar(value=0)
        self.hz = tk.StringVar(value=str(hz0))
        self.inv = tk.IntVar(value=1)
        self.ss_en = tk.IntVar(value=1 if ss0 else 0)
        self.ss_start = tk.StringVar(value="30")
        self.ss_ms = tk.StringVar(value="1500")
        self.note = tk.StringVar(value="")
        self.live = tk.StringVar(value="pin fijo en 3.3 V (apagada)")

        ttk.Label(self, textvariable=self.note, foreground="#555", wraplength=380, justify="left").grid(
            row=0, column=0, columnspan=4, sticky="w")
        self.btn = tk.Button(self, text="APAGADA", width=13, height=2, bg=C_OFF, activebackground=C_OFF,
                             font=("Helvetica", 11, "bold"), command=self.toggle)
        self.btn.grid(row=1, column=0, rowspan=2, padx=(0, 8), pady=4, sticky="ns")

        ttk.Label(self, text="Duty [%]").grid(row=1, column=1, sticky="e")
        sc = tk.Scale(self, from_=0, to=100, resolution=1, orient="horizontal", length=160,
                      variable=self.duty, showvalue=False)
        sc.grid(row=1, column=2, sticky="we")
        sc.bind("<ButtonRelease-1>", lambda e: self.send_duty())
        e = ttk.Entry(self, textvariable=self.duty, width=6)
        e.grid(row=1, column=3)
        e.bind("<Return>", lambda ev: self.send_duty())

        ttk.Label(self, text="PWM [Hz]").grid(row=2, column=1, sticky="e")
        ehz = ttk.Entry(self, textvariable=self.hz, width=8)
        ehz.grid(row=2, column=2, sticky="w")
        ehz.bind("<Return>", lambda ev: self.send_hz())
        ttk.Checkbutton(self, text="Activo en bajo", variable=self.inv, command=self.send_inv).grid(
            row=2, column=3, sticky="w")

        ss = ttk.Frame(self)
        ss.grid(row=3, column=0, columnspan=4, sticky="w", pady=(4, 0))
        ttk.Checkbutton(ss, text="Partida suave: inicio", variable=self.ss_en).pack(side="left")
        ttk.Entry(ss, textvariable=self.ss_start, width=5).pack(side="left", padx=2)
        ttk.Label(ss, text="% , rampa").pack(side="left")
        ttk.Entry(ss, textvariable=self.ss_ms, width=7).pack(side="left", padx=2)
        ttk.Label(ss, text="ms").pack(side="left")
        ttk.Button(ss, text="Aplicar", command=self.send_params).pack(side="left", padx=8)
        ttk.Label(self, textvariable=self.live).grid(row=4, column=0, columnspan=4, sticky="w")

    # ---- comandos
    def send_duty(self):
        self.app.send("%s DUTY %.1f" % (self.cmd, num(self.duty.get(), 0, 100, 0)))

    def send_hz(self):
        self.app.send("%s HZ %d" % (self.cmd, num(self.hz.get(), 5, 40000, 1000)))

    def send_inv(self):
        self.app.send("%s INV %d" % (self.cmd, self.inv.get()))

    def send_params(self):
        self.send_hz()
        self.app.send("%s SS %d %.1f %d" % (self.cmd, self.ss_en.get(), num(self.ss_start.get(), 0, 100, 20),
                                            num(self.ss_ms.get(), 0, 60000, 1000)))

    def toggle(self):
        if self.en:
            self.app.send("%s OFF" % self.cmd)
        else:
            self.send_params()
            self.send_inv()
            self.send_duty()
            self.app.send("%s ON" % self.cmd)

    # ---- estado real (viene del ESP32)
    def set_status(self, en, tgt, phys, inv):
        self.en = bool(en)
        self.btn.config(text="ENCENDIDA" if en else "APAGADA", bg=C_ON if en else C_OFF,
                        activebackground=C_ON if en else C_OFF, fg="white" if en else "black")
        if int(inv) != self.inv.get():
            self.inv.set(int(inv))
        if en:
            self.live.set("duty pedido %.0f %% = carga energizada · pin en alto %.1f %% del periodo%s" %
                          (tgt, phys, " (activo en bajo)" if inv else ""))
        else:
            self.live.set("pin fijo en 3.3 V (apagada)" if inv else "pin a tierra (apagada)")


# --------------------------------------------------------------------------
# Pestaña Examen
# --------------------------------------------------------------------------
class ExamTab(ttk.Frame):
    def __init__(self, master, app):
        super().__init__(master, padding=4)
        self.app = app
        v = lambda x: tk.StringVar(value=str(x))
        self.target, self.pduty = v(160), v(80)
        self.ss_en = tk.IntVar(value=1)
        self.ss0, self.ssms, self.hold = v(30), v(1500), v(1000)
        self.mode = tk.IntVar(value=1)
        self.fixed = v(30)
        self.slope, self.kp, self.ki, self.kd = v(-2.0), v(2), v(6), v(0)
        self.o0, self.omin, self.omax, self.win = v(30), v(0), v(100), v(1.5)
        self.endp, self.tmax = v(20), v(240)
        self.autorec = tk.IntVar(value=1)
        self.big = tk.StringVar(value="EN REPOSO")
        self.info = tk.StringVar(value="")
        self.sign = tk.StringVar(value="")
        self.summary = tk.StringVar(value="")
        self.bp = tk.StringVar(value="PAS/PAD  --- / ---")

        def entry(parent, label, var, r, c=0, w=7, unit=""):
            ttk.Label(parent, text=label).grid(row=r, column=c, sticky="e", padx=(0, 3), pady=1)
            ttk.Entry(parent, textvariable=var, width=w).grid(row=r, column=c + 1, sticky="w")
            if unit:
                ttk.Label(parent, text=unit, foreground="#666").grid(row=r, column=c + 2, sticky="w", padx=2)

        f1 = ttk.LabelFrame(self, text="1. Inflado", padding=5)
        f1.pack(fill="x", pady=2)
        entry(f1, "Presión objetivo", self.target, 0, 0, unit="mmHg")
        entry(f1, "Duty bomba", self.pduty, 1, 0, unit="%")
        ttk.Checkbutton(f1, text="Partida suave", variable=self.ss_en).grid(row=2, column=0, sticky="e")
        entry(f1, "inicio", self.ss0, 2, 1, w=5, unit="%")
        entry(f1, "rampa", self.ssms, 2, 4, w=6, unit="ms")
        entry(f1, "Espera tras inflar", self.hold, 3, 0, unit="ms")
        ttk.Label(f1, text="Durante el inflado la válvula queda cerrada. La frecuencia PWM de ambas y la casilla "
                           "'Activo en bajo' se toman de la pestaña Manual.", foreground="#666", wraplength=400,
                  justify="left").grid(
            row=4, column=0, columnspan=6, sticky="w", pady=(3, 0))

        f2 = ttk.LabelFrame(self, text="2. Desinflado", padding=5)
        f2.pack(fill="x", pady=2)
        ttk.Radiobutton(f2, text="PID de pendiente", variable=self.mode, value=1).grid(row=0, column=0, sticky="w")
        ttk.Radiobutton(f2, text="Apertura fija", variable=self.mode, value=0).grid(row=0, column=3, sticky="w")
        entry(f2, "Pendiente objetivo", self.slope, 1, 0, unit="mmHg/s")
        entry(f2, "Kp", self.kp, 2, 0, w=6)
        entry(f2, "Ki", self.ki, 2, 3, w=6)
        entry(f2, "Kd", self.kd, 2, 6, w=6)
        entry(f2, "Apertura inicial", self.o0, 3, 0, w=6, unit="%")
        entry(f2, "mín", self.omin, 3, 3, w=5, unit="%")
        entry(f2, "máx", self.omax, 3, 6, w=5, unit="%")
        entry(f2, "Ventana de pendiente", self.win, 4, 0, w=6, unit="s")
        entry(f2, "Apertura fija", self.fixed, 5, 0, w=6, unit="%")
        ttk.Label(f2, textvariable=self.sign, foreground="#444", wraplength=400, justify="left").grid(
            row=6, column=0, columnspan=9, sticky="w", pady=(3, 0))

        f3 = ttk.LabelFrame(self, text="3. Fin", padding=5)
        f3.pack(fill="x", pady=2)
        entry(f3, "Terminar bajo", self.endp, 0, 0, unit="mmHg")
        entry(f3, "Tiempo máx.", self.tmax, 0, 3, unit="s")
        ttk.Label(f3, text="Al terminar la válvula se abre del todo (venteo).", foreground="#666").grid(
            row=1, column=0, columnspan=6, sticky="w")

        bt = ttk.Frame(self)
        bt.pack(fill="x", pady=4)
        self.go = tk.Button(bt, text="INICIAR EXAMEN", bg="#1565c0", fg="white", font=("Helvetica", 12, "bold"),
                            command=self.start, height=2)
        self.go.pack(side="left", fill="x", expand=True, padx=(0, 4))
        self.stop = tk.Button(bt, text="DETENER", bg="#ef6c00", fg="white", font=("Helvetica", 12, "bold"),
                              command=lambda: app.send("EXAM STOP"), height=2)
        self.stop.pack(side="left", fill="x", expand=True)
        ttk.Checkbutton(self, text="Grabar un CSV por examen automáticamente", variable=self.autorec).pack(anchor="w")

        st = ttk.LabelFrame(self, text="Estado", padding=5)
        st.pack(fill="x", pady=2)
        self.big_lbl = tk.Label(st, textvariable=self.big, font=("Helvetica", 22, "bold"), fg="#37474f")
        self.big_lbl.pack(anchor="w")
        ttk.Label(st, textvariable=self.info, font=("Courier", 9)).pack(anchor="w")
        pa = ttk.Frame(st)
        pa.pack(fill="x", pady=(4, 0))
        self.bp_lbl = tk.Label(pa, textvariable=self.bp, font=("Helvetica", 18, "bold"), fg="#37474f")
        self.bp_lbl.pack(side="left")
        self.env_btn = ttk.Button(pa, text="Ver envolvente", state="disabled", command=app.show_osc)
        self.env_btn.pack(side="right")
        ttk.Label(st, textvariable=self.summary, font=("Courier", 9), justify="left").pack(anchor="w", pady=(4, 0))

    def start(self):
        g = lambda s, lo, hi, d: num(s.get(), lo, hi, d)
        a = self.app
        if not a.ser:
            messagebox.showinfo("Examen", "Conecta primero el puerto.")
            return
        omin, omax = g(self.omin, 0, 100, 0), g(self.omax, 0, 100, 100)
        if omin >= omax:
            messagebox.showwarning("Examen", "Apertura mín debe ser menor que máx.")
            return
        slope = g(self.slope, -20, -0.05, -2.0)
        a.send("EXAM TARGET %.1f" % g(self.target, 20, 320, 160))
        a.send("EXAM PUMP %.1f %d %.1f %d" % (g(self.pduty, 0, 100, 80), self.ss_en.get(), g(self.ss0, 0, 100, 30),
                                              g(self.ssms, 0, 60000, 1500)))
        a.send("EXAM HOLD %d" % g(self.hold, 0, 60000, 1000))
        a.send("EXAM END %.1f" % g(self.endp, 0, 250, 20))
        a.send("EXAM TMAX %d" % g(self.tmax, 10, 1200, 240))
        a.send("EXAM MODE %d" % self.mode.get())
        a.send("EXAM FIXED %.1f" % g(self.fixed, 0, 100, 30))
        a.send("EXAM PID %.3f %.3f %.3f %.3f %.1f %.1f %.1f %.2f" % (
            slope, g(self.kp, 0, 1000, 2), g(self.ki, 0, 1000, 6), g(self.kd, 0, 1000, 0),
            g(self.o0, 0, 100, 30), omin, omax, g(self.win, 0.5, 4.5, 1.5)))
        a.exam_target_slope = slope if self.mode.get() == 1 else None
        if self.autorec.get() and not a.csv_f:
            a.start_rec("examen")
            a.auto_rec = True
        a.send("EXAM START")

    def update_sign(self, vno, vinv):
        self.sign.set("Válvula %s: más duty (energizada) = %s desinflado. La polaridad del pin (%s) no cambia este "
                      "sentido. El PID trabaja en 'apertura' y ya lo resuelve; no hay que ajustar nada." % (
                          "NA" if vno else "NC", "menos" if vno else "más",
                          "activo en bajo" if vinv else "activo en alto"))

    def update_state(self, state, t_ms, slope_fw, valid, opening, reason):
        txt = PHASE_ES.get(state, state)
        if state == "ABORT":
            txt += ": " + reason
        self.big.set(txt)
        self.big_lbl.config(fg={"INFLATE": "#1565c0", "HOLD": "#6a1b9a", "DEFLATE": "#00695c", "DONE": "#2e7d32",
                                "ABORT": "#c62828"}.get(state, "#37474f"))
        self.info.set("t examen %6.1f s · apertura %5.1f %% · pendiente fw %s" % (
            t_ms / 1000.0, opening, ("%+.2f mmHg/s" % slope_fw) if valid else "--"))
        self.go.config(state="disabled" if state in ACTIVE else "normal")


# --------------------------------------------------------------------------
# Aplicación
# --------------------------------------------------------------------------
class App:
    def __init__(self, root, port=None, baud=460800):
        self.root = root
        root.title("Banco de presión — ESP32")
        self.ser = None
        self.rx = queue.Queue()
        self.wlock = threading.Lock()
        self.fs = SAMPLE_HZ
        self.fdc, self.fac = StreamFilter(self.fs), StreamFilter(self.fs)
        mk = lambda: collections.deque(maxlen=HIST)
        self.t, self.mm, self.dcmv, self.acmv = mk(), mk(), mk(), mk()
        self.fmm, self.fac_, self.sl, self.ph = mk(), mk(), mk(), mk()
        self.t0 = None
        self.status = {}
        self.ex_state = None
        self.exam_target_slope = None
        self.osc = None                 # último resultado de oscilometria.estimar
        self.events = []
        self.ev_artists = []
        self.csv_f = self.csv_w = None
        self.auto_rec = False
        self.rec_name = ""
        self.pause = tk.IntVar(value=0)
        self.raw = tk.IntVar(value=0)
        self.win = tk.StringVar(value="30")
        self.swin = tk.StringVar(value="2.0")
        self.slope_n = int(2.0 * self.fs)

        self._build(port, baud)
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.bind("<Escape>", lambda e: self.send("ALLOFF"))
        root.after(20, self.poll)
        root.after(120, self.redraw)
        root.after(500, self.ping)

    # ---------------- interfaz ----------------
    def _build(self, port, baud):
        top = ttk.Frame(self.root, padding=4)
        top.pack(fill="x")
        ttk.Label(top, text="Puerto").pack(side="left")
        self.port = ttk.Combobox(top, width=20, values=self._ports())
        self.port.pack(side="left", padx=4)
        if port:
            self.port.set(port)
        elif self.port["values"]:
            self.port.current(0)
        ttk.Label(top, text="Baud").pack(side="left")
        self.baud = ttk.Entry(top, width=8)
        self.baud.insert(0, str(baud))
        self.baud.pack(side="left", padx=4)
        self.cbtn = ttk.Button(top, text="Conectar", command=self.connect)
        self.cbtn.pack(side="left", padx=4)
        ttk.Button(top, text="↻", width=3, command=lambda: self.port.config(values=self._ports())).pack(side="left")
        self.rec_btn = ttk.Button(top, text="Grabar CSV", command=self.toggle_rec)
        self.rec_btn.pack(side="right")
        ttk.Label(top, text="Ventana [s]").pack(side="right", padx=(8, 2))
        ttk.Combobox(top, textvariable=self.win, values=["10", "30", "60", "120", "180"], width=5).pack(side="right")
        ttk.Checkbutton(top, text="Pausar gráfico", variable=self.pause).pack(side="right", padx=8)

        body = ttk.Frame(self.root)
        body.pack(fill="both", expand=True)
        left = ttk.Frame(body)
        left.pack(side="left", fill="both", expand=True)
        right = ttk.Frame(body, padding=4)
        right.pack(side="right", fill="y")

        # ---- cabecera: presión y pendiente
        big = ttk.Frame(left)
        big.pack(fill="x")
        self.big = tk.Label(big, text="---.-", font=("Helvetica", 80, "bold"), fg="#103060")
        self.big.pack(side="left", padx=10)
        sub = ttk.Frame(big)
        sub.pack(side="left", padx=4)
        tk.Label(sub, text="mmHg", font=("Helvetica", 26)).pack(anchor="w")
        self.small = tk.Label(sub, text="DC - mV   AC - mV", font=("Courier", 10))
        self.small.pack(anchor="w")
        self.fault = tk.Label(sub, text="", font=("Helvetica", 14, "bold"), fg="red")
        self.fault.pack(anchor="w")
        sl = ttk.Frame(big)
        sl.pack(side="right", padx=14)
        tk.Label(sl, text="pendiente", font=("Helvetica", 11)).pack(anchor="e")
        self.slope_lbl = tk.Label(sl, text="--", font=("Helvetica", 36, "bold"), fg="#00695c")
        self.slope_lbl.pack(anchor="e")
        self.slope_sub = tk.Label(sl, text="mmHg/s", font=("Helvetica", 11))
        self.slope_sub.pack(anchor="e")

        # ---- gráficos
        self.fig = Figure(figsize=(7.6, 4.9), dpi=90)
        gs = self.fig.add_gridspec(3, 1, height_ratios=[3, 2, 3], hspace=0.10)
        self.ax1 = self.fig.add_subplot(gs[0])
        self.ax2 = self.fig.add_subplot(gs[1], sharex=self.ax1)
        self.ax3 = self.fig.add_subplot(gs[2], sharex=self.ax1)
        self.raw1, = self.ax1.plot([], [], lw=0.7, color="#90a4c8", alpha=0.7)
        self.l1, = self.ax1.plot([], [], lw=1.1, color="#1f4e9c")
        self.l2, = self.ax2.plot([], [], lw=1.0, color="#00796b")
        self.tgt_line = self.ax2.axhline(0, color="#c62828", lw=0.8, ls="--", visible=False)
        self.raw3, = self.ax3.plot([], [], lw=0.6, color="#e0b090", alpha=0.7)
        self.l3, = self.ax3.plot([], [], lw=0.9, color="#c0501a")
        self.ax1.set_ylabel("DC [mmHg]")
        self.ax2.set_ylabel("pendiente [mmHg/s]")
        self.ax3.set_ylabel("AC [mV]")
        self.ax3.set_xlabel("t [s]")
        for a in (self.ax1, self.ax2, self.ax3):
            a.grid(True, alpha=0.3)
        self.ax1.tick_params(labelbottom=False)
        self.ax2.tick_params(labelbottom=False)
        self.fig.subplots_adjust(left=0.10, right=0.985, top=0.985, bottom=0.075)
        self.canvas = FigureCanvasTkAgg(self.fig, master=left)
        self.canvas.get_tk_widget().pack(fill="both", expand=True)

        # ---- filtros y pendiente
        fb = ttk.LabelFrame(left, text="Filtros (solo visualización y pendiente; el PID del ESP32 usa su propia señal)",
                            padding=3)
        fb.pack(fill="x", side="bottom", before=self.canvas.get_tk_widget())
        self.fbar_dc = FilterBar(fb, "DC", lambda k, a, b: self.set_filter(self.fdc, k, a, b))
        self.fbar_dc.grid(row=0, column=0, sticky="w")
        self.fbar_ac = FilterBar(fb, "AC", lambda k, a, b: self.set_filter(self.fac, k, a, b))
        self.fbar_ac.grid(row=1, column=0, sticky="w", pady=(2, 0))
        o = ttk.Frame(fb)
        o.grid(row=0, column=1, rowspan=2, padx=18, sticky="w")
        ttk.Label(o, text="Ventana de pendiente [s]").grid(row=0, column=0, sticky="e")
        e = ttk.Entry(o, textvariable=self.swin, width=6)
        e.grid(row=0, column=1, padx=3)
        e.bind("<Return>", lambda ev: self.set_slope_window())
        e.bind("<FocusOut>", lambda ev: self.set_slope_window())
        ttk.Checkbutton(o, text="Superponer señal cruda", variable=self.raw).grid(row=1, column=0, columnspan=2,
                                                                                  sticky="w")

        # ---- panel derecho
        tk.Button(right, text="PARO TOTAL  (Esc)", bg="#c62828", fg="white", font=("Helvetica", 14, "bold"),
                  command=lambda: self.send("ALLOFF")).pack(fill="x", pady=(0, 4))
        ttk.Button(right, text="Despejar falla", command=lambda: self.send("CLEAR")).pack(fill="x", pady=(0, 6))
        nb = self.nb = ttk.Notebook(right)
        nb.pack(fill="x")
        man = ttk.Frame(nb, padding=2)
        nb.add(man, text="  Manual  ")
        self.exam = ExamTab(nb, self)
        nb.add(self.exam, text="  Examen  ")

        self.pump = ActPanel(man, self, "Bomba", "PUMP", 20000, True)
        self.pump.pack(fill="x", pady=3)
        self.pump.note.set("Duty = fracción del periodo con la bomba energizada. Encendida = PWM; apagada = pin fijo en su nivel inactivo (3.3 V si activo en bajo), sin PWM.")
        self.valve = ActPanel(man, self, "Válvula", "VALVE", 10, False)
        self.valve.pack(fill="x", pady=3)
        self.valve.note.set("Válvula normalmente abierta: duty 100 % = energizada = cierra (retiene); apagada = abierta (ventea). La casilla solo cambia la polaridad del pin; solo se cambia con la salida apagada.")

        cal = ttk.LabelFrame(man, text="Sensor", padding=6)
        cal.pack(fill="x", pady=3)
        ttk.Button(cal, text="Tarar: atmósfera = 0 mmHg", command=self.zero).grid(row=0, column=0, columnspan=3,
                                                                               sticky="we")
        self.pref = tk.StringVar(value="100")
        ttk.Label(cal, text="P ref [mmHg]").grid(row=1, column=0, sticky="e")
        ttk.Entry(cal, textvariable=self.pref, width=7).grid(row=1, column=1)
        ttk.Button(cal, text="Calibrar pendiente", command=self.cal).grid(row=1, column=2, padx=4)
        self.lim = tk.StringVar(value="300")
        ttk.Label(cal, text="Límite [mmHg]").grid(row=2, column=0, sticky="e")
        ttk.Entry(cal, textvariable=self.lim, width=7).grid(row=2, column=1)
        ttk.Button(cal, text="Fijar límite", command=lambda: self.send("LIMIT " + self.lim.get())).grid(
            row=2, column=2, padx=4)
        self.calinfo = ttk.Label(cal, text="offset - mV · pendiente - mV/mmHg")
        self.calinfo.grid(row=3, column=0, columnspan=3, sticky="w")

        self.log = tk.Text(right, height=7, width=58, state="disabled", font=("Courier", 8))
        self.log.pack(fill="x", pady=3)

    def _ports(self):
        return [p.device for p in serial.tools.list_ports.comports()]

    def logmsg(self, s):
        self.log.config(state="normal")
        self.log.insert("end", s + "\n")
        self.log.see("end")
        if int(self.log.index("end-1c").split(".")[0]) > 200:
            self.log.delete("1.0", "50.0")
        self.log.config(state="disabled")

    # ---------------- serial ----------------
    def connect(self):
        if self.ser:
            self.disconnect()
            return
        name = self.port.get().strip()
        try:
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = name, int(self.baud.get()), 0.1
            s.dtr = False
            s.rts = False
            s.open()
            self.ser = s
        except Exception as e:
            messagebox.showerror("Puerto", str(e))
            return
        self.t0 = None
        for d in (self.t, self.mm, self.dcmv, self.acmv, self.fmm, self.fac_, self.sl, self.ph):
            d.clear()
        self.fdc.reset()
        self.fac.reset()
        self.events.clear()
        self.ex_state = None
        self.cbtn.config(text="Desconectar")
        self.logmsg("conectado a " + name)
        threading.Thread(target=self._reader, args=(self.ser,), daemon=True).start()

    def disconnect(self):
        if self.ser:
            try:
                self.send("ALLOFF")
                time.sleep(0.05)
                self.ser.close()
            except Exception:
                pass
        self.ser = None
        self.cbtn.config(text="Conectar")

    def _reader(self, ser):
        while self.ser is ser:
            try:
                raw = ser.readline()
            except Exception as e:
                self.rx.put("E,puerto: %s" % e)
                break
            if raw:
                self.rx.put(raw.decode("ascii", "ignore").strip())

    def send(self, line):
        if not self.ser:
            return
        try:
            with self.wlock:
                self.ser.write((line + "\n").encode())
        except Exception as e:
            self.logmsg("error al enviar: %s" % e)

    def ping(self):
        self.send("PING")
        self.root.after(500, self.ping)

    # ---------------- datos ----------------
    def poll(self):
        rows = []
        for _ in range(800):
            try:
                line = self.rx.get_nowait()
            except queue.Empty:
                break
            r = self.parse(line)
            if r is not None:
                rows.append(r)
        if rows:
            self.ingest(rows)
        self.root.after(20, self.poll)

    def parse(self, line):
        try:
            if line.startswith("D,"):
                f = line.split(",")
                return [float(v) for v in f[1:8]]
            if line.startswith("S,"):
                f = line.split(",")
                st = {k: (v if k == "fault" else float(v)) for k, v in zip(S_FIELDS, f[1:])}
                self.status = st
                self.pump.set_status(st["p_en"], st["p_tgt"], st["p_phys"], st["p_inv"])
                self.valve.set_status(st["v_en"], st["v_tgt"], st["v_phys"], st["v_inv"])
                self.fault.config(text="" if st["fault"] == "OK" else "FALLA: " + st["fault"])
                self.calinfo.config(text="offset %.1f mV · pendiente %.3f mV/mmHg · límite %.0f mmHg" %
                                    (st["off"], st["slp"], st["lim"]))
                self.exam.update_sign(st["vno"] != 0, st["v_inv"] != 0)
            elif line.startswith("X,"):
                f = line.split(",")
                self.on_exam(f[1], float(f[2]), float(f[3]), int(f[4]), float(f[5]), f[6])
            elif line.startswith(("I,", "E,")):
                self.logmsg(line)
        except (ValueError, IndexError):
            pass  # basura del bootloader u otra línea corrupta
        return None

    def ingest(self, rows):
        a = np.array(rows, float)                     # t_ms, mmHg, dc, ac, fase, bomba%, valvula%
        if self.t0 is None:
            self.t0 = a[0, 0]
        ts = (a[:, 0] - self.t0) / 1000.0
        fm = self.fdc.process(a[:, 1])
        fa = self.fac.process(a[:, 3])
        n = self.slope_n
        prev = (np.fromiter(itertools.islice(reversed(self.fmm), n - 1), float)[::-1]
                if n > 1 and len(self.fmm) else np.empty(0))
        x = np.concatenate([prev, fm])
        sl = np.full(len(x), np.nan)
        if len(x) >= n:
            sl[n - 1:] = rolling_slope(x, n, self.fs)
        sl = sl[len(prev):]
        self.t.extend(ts)
        self.mm.extend(a[:, 1])
        self.dcmv.extend(a[:, 2])
        self.acmv.extend(a[:, 3])
        self.fmm.extend(fm)
        self.fac_.extend(fa)
        self.sl.extend(sl)
        self.ph.extend(a[:, 4])
        if self.csv_w:
            for i in range(len(a)):
                self.csv_w.writerow(["%.3f" % ts[i], "%d" % a[i, 0], "%.2f" % a[i, 1], "%.2f" % fm[i],
                                     "%.1f" % a[i, 2], "%.1f" % a[i, 3], "%.1f" % fa[i],
                                     "" if np.isnan(sl[i]) else "%.3f" % sl[i], "%d" % a[i, 4],
                                     "%.1f" % a[i, 5], "%.1f" % a[i, 6]])

    # ---------------- filtros / pendiente ----------------
    def set_filter(self, filt, kind, p1, p2):
        err = filt.configure(kind, p1, p2)
        if err:
            self.logmsg("E,filtro: " + err)
            return
        self.refilter_all()

    def refilter_all(self):
        self.fdc.reset()
        self.fac.reset()
        if self.mm:
            self.fmm.clear()
            self.fmm.extend(self.fdc.process(np.array(self.mm)))
            self.fac_.clear()
            self.fac_.extend(self.fac.process(np.array(self.acmv)))
        self.recompute_slope()

    def set_slope_window(self):
        w = num(self.swin.get(), 0.2, 20.0, 2.0)
        self.swin.set("%g" % w)
        self.slope_n = max(3, int(round(w * self.fs)))
        self.recompute_slope()

    def recompute_slope(self):
        self.sl.clear()
        n = self.slope_n
        x = np.array(self.fmm)
        sl = np.full(len(x), np.nan)
        if len(x) >= n:
            sl[n - 1:] = rolling_slope(x, n, self.fs)
        self.sl.extend(sl)

    # ---------------- examen ----------------
    def on_exam(self, state, t_ms, slope_fw, valid, opening, reason):
        self.exam.update_state(state, t_ms, slope_fw, valid, opening, reason)
        if state != self.ex_state:
            prev, self.ex_state = self.ex_state, state
            if prev is not None and state != "IDLE":
                lab = {"INFLATE": "inicio", "HOLD": "espera", "DEFLATE": "desinfla", "DONE": "fin",
                       "ABORT": "abort"}.get(state, state)
                self.events.append((self.t[-1] if self.t else 0.0, lab))
            if state == "INFLATE":
                self.exam.summary.set("")
                self.exam.bp.set("PAS/PAD  --- / ---")
                self.exam.bp_lbl.config(fg="#37474f")
                self.exam.env_btn.config(state="disabled")
            if prev in ACTIVE and state in ("DONE", "ABORT"):
                self.root.after(400, lambda: self.finish_exam(state, reason))

    def finish_exam(self, state, reason):
        txt = self.exam_summary()
        if state == "DONE":
            txt = self.osc_summary() + "\n" + txt
        if self.auto_rec:
            self.stop_rec()
            self.auto_rec = False
            txt += "\nCSV: " + self.rec_name
        if state == "ABORT":
            txt = "Abortado (%s)\n" % reason + txt
        self.exam.summary.set(txt)

    def osc_summary(self):
        """PAS / PAD / PAM por oscilometría sobre el último desinflado (ver oscilometria.py)."""
        r = self.osc = oscilometria.estimar(np.array(self.t), np.array(self.mm), np.array(self.ph), fs=self.fs)
        f = lambda v: "---" if np.isnan(v) else "%.0f" % v
        self.exam.bp.set("PAS/PAD  %s / %s mmHg   (PAM %s · FC %s)" % (f(r.pas), f(r.pad), f(r.pam), f(r.fc)))
        self.exam.bp_lbl.config(fg="#2e7d32" if r.ok else "#ef6c00")
        self.exam.env_btn.config(state="normal" if len(r.t_seg) else "disabled")
        self.logmsg("I,oscilometría: " + oscilometria.resumen(r).replace("\n", " | "))
        return oscilometria.resumen(r)

    def show_osc(self):
        if self.osc is None:
            return
        win = tk.Toplevel(self.root)
        win.title("Oscilometría — envolvente")
        fig = Figure(figsize=(8.5, 6.5), dpi=90)
        oscilometria.graficar(self.osc, fig, self.rec_name)
        FigureCanvasTkAgg(fig, master=win).get_tk_widget().pack(fill="both", expand=True)

    def exam_summary(self):
        ph = np.array(self.ph)
        if not len(ph):
            return ""
        idx = np.where(ph == 3)[0]
        if not len(idx):
            return "Sin fase de desinflado registrada."
        # último tramo contiguo
        brk = np.where(np.diff(idx) > 1)[0]
        i0 = idx[brk[-1] + 1] if len(brk) else idx[0]
        i1 = idx[-1]
        t = np.array(self.t)[i0:i1 + 1]
        p = np.array(self.fmm)[i0:i1 + 1]
        s = np.array(self.sl)[i0:i1 + 1]
        dur = t[-1] - t[0]
        out = "Desinflado: %.0f → %.0f mmHg en %.1f s (media %.2f mmHg/s)" % (p[0], p[-1], dur, (p[0] - p[-1]) / dur)
        m = (t > t[0] + 6.0) & (t < t[-1] - 2.0) & ~np.isnan(s)
        if m.sum() > 20:
            v = s[m]
            out += "\nPendiente (vent. %.1f s): media %+.2f · σ %.2f · mín %+.2f · máx %+.2f mmHg/s" % (
                self.slope_n / self.fs, v.mean(), v.std(), v.min(), v.max())
            if self.exam_target_slope is not None:
                out += "\nA ±0.5 mmHg/s del objetivo (%+.1f): %.0f %% del tiempo" % (
                    self.exam_target_slope, 100 * np.mean(abs(v - self.exam_target_slope) < 0.5))
        return out

    # ---------------- gráficos ----------------
    def redraw(self):
        self.root.after(120, self.redraw)
        if not self.t:
            return
        n_big = min(len(self.fmm), SAMPLE_HZ // 2)
        mm = float(np.mean(list(itertools.islice(reversed(self.fmm), n_big))))
        self.big.config(text="%6.1f" % mm)
        self.small.config(text="DC %7.1f mV   AC %7.1f mV" % (self.dcmv[-1], self.acmv[-1]))
        sl = self.sl[-1]
        if np.isnan(sl):
            self.slope_lbl.config(text="--")
        else:
            self.slope_lbl.config(text="%+.2f" % sl)
        self.slope_sub.config(text="mmHg/s · ventana %.1f s" % (self.slope_n / self.fs))
        if self.pause.get():
            return
        w = min(max(num(self.win.get(), 2, MAX_WINDOW_S, 30), 2), MAX_WINDOW_S)
        nvis = int(w * SAMPLE_HZ) + 2
        sel = lambda d: np.fromiter(itertools.islice(reversed(d), nvis), float)[::-1]
        t, f1, f3, s2 = sel(self.t), sel(self.fmm), sel(self.fac_), sel(self.sl)
        m = t >= t[-1] - w
        t, f1, f3, s2 = t[m], f1[m], f3[m], s2[m]
        self.l1.set_data(t, f1)
        self.l2.set_data(t, s2)
        self.l3.set_data(t, f3)
        show_raw = bool(self.raw.get())
        if show_raw:
            r1, r3 = sel(self.mm)[m], sel(self.acmv)[m]
            self.raw1.set_data(t, r1 - (r1.mean() - f1.mean()))
            self.raw3.set_data(t, r3 - (r3.mean() - f3.mean()))
        else:
            self.raw1.set_data([], [])
            self.raw3.set_data([], [])
        self.ax1.set_xlim(t[-1] - w, t[-1] + 0.04 * w)
        lo1, hi1 = f1.min(), f1.max()
        self.ax1.set_ylim(min(lo1, 0) - 5, max(hi1, 20) + 5)
        fin = s2[np.isfinite(s2)]
        tgt = self.exam_target_slope
        self.tgt_line.set_visible(tgt is not None)
        if tgt is not None:
            self.tgt_line.set_ydata([tgt, tgt])
        if len(fin):
            lo, hi = float(np.clip(fin.min(), -30, 30)), float(np.clip(fin.max(), -30, 30))
            if tgt is not None:
                lo, hi = min(lo, tgt), max(hi, tgt)
            mid, half = (lo + hi) / 2, max((hi - lo) / 2 * 1.2, 2.0)
            self.ax2.set_ylim(mid - half, mid + half)
        lo3, hi3 = f3.min(), f3.max()
        mid, half = (lo3 + hi3) / 2, max((hi3 - lo3) / 2 * 1.2, 50)
        self.ax3.set_ylim(mid - half, mid + half)
        for art in self.ev_artists:
            art.remove()
        self.ev_artists = []
        for k, (te, lab) in enumerate(self.events):
            if t[0] <= te <= t[-1]:
                for ax in (self.ax1, self.ax2, self.ax3):
                    self.ev_artists.append(ax.axvline(te, color="#555", lw=0.8, ls=":"))
                self.ev_artists.append(self.ax1.text(te, 0.97 - 0.08 * (k % 3), " " + lab, transform=self.ax1.get_xaxis_transform(),
                                                     va="top", fontsize=8, color="#333"))
        self.canvas.draw_idle()

    # ---------------- calibración ----------------
    def zero(self):
        if messagebox.askyesno("Tarar", "¿Manga ventilada, a presión atmosférica y bomba apagada?"):
            self.send("ZERO")

    def cal(self):
        try:
            pref = float(self.pref.get())
            off = self.status["off"]
        except (ValueError, KeyError):
            messagebox.showwarning("Calibrar", "Falta P ref válida o conexión.")
            return
        if pref < 30 or len(self.dcmv) < SAMPLE_HZ:
            messagebox.showwarning("Calibrar", "Usa una referencia ≥ 30 mmHg y espera 1 s de datos.")
            return
        dcm = sum(itertools.islice(reversed(self.dcmv), SAMPLE_HZ)) / SAMPLE_HZ
        slope = (dcm - off) / pref
        if not 2 <= slope <= 30:
            messagebox.showwarning("Calibrar", "Pendiente %.2f mV/mmHg fuera de rango; ¿tomaste el cero?" % slope)
            return
        if messagebox.askyesno("Calibrar", "Nueva pendiente: %.3f mV/mmHg. ¿Aplicar?" % slope):
            self.send("CAL %.4f" % slope)

    # ---------------- CSV ----------------
    def start_rec(self, prefix="medicion"):
        name = datetime.now().strftime(prefix + "_%Y%m%d_%H%M%S.csv")
        self.csv_f = open(name, "w", newline="")
        self.csv_w = csv.writer(self.csv_f)
        self.csv_w.writerow(["t_s", "esp_ms", "mmHg_crudo", "mmHg_filtrado", "dc_mV", "ac_mV_crudo",
                             "ac_mV_filtrado", "pendiente_mmHg_s", "fase", "bomba_pin_pct", "valvula_pin_pct"])
        self.rec_name = name
        self.rec_btn.config(text="Detener (%s)" % name)
        self.logmsg("I,grabando " + name)

    def stop_rec(self):
        if self.csv_f:
            self.csv_f.close()
        self.csv_f = self.csv_w = None
        self.rec_btn.config(text="Grabar CSV")

    def toggle_rec(self):
        if self.csv_f:
            self.stop_rec()
            self.auto_rec = False
        else:
            self.start_rec()

    def close(self):
        self.disconnect()
        self.stop_rec()
        self.root.destroy()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--port")
    ap.add_argument("--baud", type=int, default=460800)
    args = ap.parse_args()
    root = tk.Tk()
    App(root, args.port, args.baud)
    root.mainloop()