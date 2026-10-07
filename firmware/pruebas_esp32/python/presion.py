#!/usr/bin/env python3
"""Panel del banco de pruebas de presión (ESP32 por serial).

Requisitos:  pip install pyserial matplotlib numpy
Uso:         python panel_presion.py
Puerto "SIM" = simulador interno (para probar la GUI sin hardware).
"""
import collections
import csv
import math
import queue
import random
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

SAMPLE_HZ = 200
MAX_WINDOW_S = 120


# --------------------------------------------------------------------------
# Simulador: imita el protocolo del firmware (solo para probar la GUI)
# --------------------------------------------------------------------------
class SimPort:
    def __init__(self):
        self.q = queue.Queue()
        self.alive = True
        self.P = 0.0
        self.off, self.slope, self.limit = 200.0, 8.3333, 300.0
        self.fault = "OK"
        self.act = {k: dict(en=0, tgt=0.0, hz=20000 if k == "PUMP" else 100, ss=0,
                            s0=20.0, ms=1000, ton=0.0) for k in ("PUMP", "VALVE")}
        self.t0 = time.time()
        self.lock = threading.Lock()
        threading.Thread(target=self._run, daemon=True).start()

    def _cur(self, k):
        a = self.act[k]
        if not a["en"]:
            return 0.0
        el = (time.time() - a["ton"]) * 1000
        if a["ss"] and el < a["ms"] and a["s0"] < a["tgt"]:
            return a["s0"] + (a["tgt"] - a["s0"]) * el / a["ms"]
        return a["tgt"]

    def _status(self):
        p, v = self.act["PUMP"], self.act["VALVE"]
        return ("S,%s,%d,%.1f,%.1f,%d,%d,%.1f,%d,%d,%.1f,%.1f,%d,%d,%.1f,%d,%.1f,%.4f,%.1f,2000\n" % (
            self.fault, p["en"], p["tgt"], self._cur("PUMP"), p["hz"], p["ss"], p["s0"], p["ms"],
            v["en"], v["tgt"], self._cur("VALVE"), v["hz"], v["ss"], v["s0"], v["ms"],
            self.off, self.slope, self.limit))

    def _run(self):
        dt = 1.0 / SAMPLE_HZ
        nxt = time.time()
        n = 0
        while self.alive:
            nxt += dt
            with self.lock:
                dp = self._cur("PUMP") / 100.0
                dv = self._cur("VALVE") / 100.0
                inflow = 40.0 * dp
                leak = (0.5 + 25.0 * (1 - dv)) * self.P / 100.0
                self.P = max(0.0, self.P + (inflow - leak) * dt)
                t = time.time() - self.t0
                env = math.exp(-((self.P - 93) ** 2) / (2 * (32 if self.P > 93 else 14) ** 2))
                pulse = 46 * 8.33 * env * (math.sin(2 * math.pi * t) + 0.25 * math.sin(4 * math.pi * t - 0.8)) / 1.213
                dc = self.off + self.slope * self.P + random.gauss(0, 1.5)
                ac = 1650 + pulse + random.gauss(0, 1.5)
                mm = (dc - self.off) / self.slope
                if mm > self.limit and self.fault == "OK":
                    self.fault = "OVERPRESSURE"
                    for k in self.act:
                        self.act[k]["en"] = 0
                    self.q.put(b"E,FALLA OVERPRESSURE: actuadores en estado seguro\n")
                self.q.put(("D,%d,%.2f,%.1f,%.1f\n" % (t * 1000, mm, dc, ac)).encode())
                n += 1
                if n % (SAMPLE_HZ // 5) == 0:
                    self.q.put(self._status().encode())
            time.sleep(max(0, nxt - time.time()))

    def readline(self):
        try:
            return self.q.get(timeout=0.1)
        except queue.Empty:
            return b""

    def write(self, data):
        with self.lock:
            for line in data.decode().splitlines():
                self._cmd(line.upper().replace(",", " ").split())

    def _cmd(self, t):
        if not t:
            return
        if t[0] in ("PUMP", "VALVE") and len(t) >= 2:
            a = self.act[t[0]]
            if t[1] == "ON":
                if self.fault == "OK":
                    a["en"], a["ton"] = 1, time.time()
            elif t[1] == "OFF":
                a["en"] = 0
            elif t[1] == "DUTY":
                a["tgt"] = float(t[2])
            elif t[1] == "HZ":
                a["hz"] = int(float(t[2]))
            elif t[1] == "SS":
                a["ss"], a["s0"], a["ms"] = int(float(t[2])), float(t[3]), int(float(t[4]))
        elif t[0] == "ALLOFF":
            for k in self.act:
                self.act[k]["en"] = 0
        elif t[0] == "CLEAR":
            self.fault = "OK"
        elif t[0] == "ZERO":
            self.off = 200.0 + random.uniform(-3, 3)
            self.q.put(("I,ZERO offset=%.1f mV\n" % self.off).encode())
        elif t[0] == "CAL":
            self.slope = float(t[1])
        elif t[0] == "LIMIT":
            self.limit = float(t[1])

    def close(self):
        self.alive = False


# --------------------------------------------------------------------------
# Panel de un actuador
# --------------------------------------------------------------------------
class ActPanel(ttk.LabelFrame):
    def __init__(self, master, app, title, cmd, note, hz0, ss0):
        super().__init__(master, text=title, padding=6)
        self.app, self.cmd = app, cmd
        self.is_on = False
        self.duty = tk.DoubleVar(value=0)
        self.hz = tk.StringVar(value=str(hz0))
        self.ss_en = tk.IntVar(value=1 if ss0 else 0)
        self.ss_start = tk.StringVar(value="30")
        self.ss_ms = tk.StringVar(value="1500")
        self.live = tk.StringVar(value="duty aplicado: -")

        ttk.Label(self, text=note, foreground="#555").grid(row=0, column=0, columnspan=4, sticky="w")
        self.btn = tk.Button(self, text="ENCENDER", width=12, bg="#d8e8d8", command=self.toggle)
        self.btn.grid(row=1, column=0, rowspan=2, padx=(0, 8), pady=4, sticky="ns")

        ttk.Label(self, text="Duty [%]").grid(row=1, column=1, sticky="e")
        sc = tk.Scale(self, from_=0, to=100, resolution=1, orient="horizontal", length=170,
                      variable=self.duty, showvalue=False)
        sc.grid(row=1, column=2, sticky="we")
        sc.bind("<ButtonRelease-1>", lambda e: self.send_duty())
        e = ttk.Entry(self, textvariable=self.duty, width=6)
        e.grid(row=1, column=3)
        e.bind("<Return>", lambda ev: self.send_duty())

        ttk.Label(self, text="PWM [Hz]").grid(row=2, column=1, sticky="e")
        ttk.Entry(self, textvariable=self.hz, width=8).grid(row=2, column=2, sticky="w")

        ss = ttk.Frame(self)
        ss.grid(row=3, column=0, columnspan=4, sticky="w", pady=(4, 0))
        ttk.Checkbutton(ss, text="Partida suave: inicio", variable=self.ss_en).pack(side="left")
        ttk.Entry(ss, textvariable=self.ss_start, width=5).pack(side="left", padx=2)
        ttk.Label(ss, text="% , rampa").pack(side="left")
        ttk.Entry(ss, textvariable=self.ss_ms, width=7).pack(side="left", padx=2)
        ttk.Label(ss, text="ms").pack(side="left")
        ttk.Button(ss, text="Aplicar", command=self.send_params).pack(side="left", padx=8)
        ttk.Label(self, textvariable=self.live).grid(row=4, column=0, columnspan=4, sticky="w")

    def _num(self, v, lo, hi, default):
        try:
            return min(max(float(v), lo), hi)
        except ValueError:
            return default

    def send_duty(self):
        self.app.send("%s DUTY %.1f" % (self.cmd, self._num(self.duty.get(), 0, 100, 0)))

    def send_params(self):
        self.app.send("%s HZ %d" % (self.cmd, self._num(self.hz.get(), 5, 40000, 1000)))
        self.app.send("%s SS %d %.1f %d" % (self.cmd, self.ss_en.get(),
                                            self._num(self.ss_start.get(), 0, 100, 20),
                                            self._num(self.ss_ms.get(), 0, 60000, 1000)))

    def toggle(self):
        if self.is_on:
            self.app.send("%s OFF" % self.cmd)
        else:
            self.send_params()
            self.send_duty()
            self.app.send("%s ON" % self.cmd)

    def set_status(self, en, tgt, cur):
        self.is_on = bool(en)
        self.btn.config(text="APAGAR" if en else "ENCENDER", bg="#f0b0a0" if en else "#d8e8d8")
        self.live.set("duty aplicado: %.1f %%   (pedido %.0f %%)" % (cur, tgt))


# --------------------------------------------------------------------------
# Aplicación
# --------------------------------------------------------------------------
class App:
    def __init__(self, root):
        self.root = root
        root.title("Banco de presión — ESP32")
        self.ser = None
        self.rx = queue.Queue()
        self.wlock = threading.Lock()
        n = MAX_WINDOW_S * SAMPLE_HZ + 500
        self.t = collections.deque(maxlen=n)
        self.p = collections.deque(maxlen=n)
        self.dc = collections.deque(maxlen=n)
        self.ac = collections.deque(maxlen=n)
        self.t0 = None
        self.status = {}
        self.csv_f = self.csv_w = None
        self.pause = tk.IntVar(value=0)
        self.win = tk.StringVar(value="30")

        self._build()
        root.protocol("WM_DELETE_WINDOW", self.close)
        root.bind("<Escape>", lambda e: self.send("ALLOFF"))
        root.after(20, self.poll)
        root.after(100, self.redraw)
        root.after(500, self.ping)

    # ---------------- interfaz ----------------
    def _build(self):
        top = ttk.Frame(self.root, padding=4)
        top.pack(fill="x")
        ttk.Label(top, text="Puerto").pack(side="left")
        self.port = ttk.Combobox(top, width=22, values=self._ports())
        self.port.pack(side="left", padx=4)
        if self.port["values"]:
            self.port.current(0)
        ttk.Label(top, text="Baud").pack(side="left")
        self.baud = ttk.Entry(top, width=8)
        self.baud.insert(0, "460800")
        self.baud.pack(side="left", padx=4)
        self.cbtn = ttk.Button(top, text="Conectar", command=self.connect)
        self.cbtn.pack(side="left", padx=4)
        ttk.Button(top, text="↻", width=3, command=lambda: self.port.config(values=self._ports())).pack(side="left")
        self.rec_btn = ttk.Button(top, text="Grabar CSV", command=self.toggle_rec)
        self.rec_btn.pack(side="right")
        ttk.Label(top, text="Ventana [s]").pack(side="right", padx=(8, 2))
        ttk.Combobox(top, textvariable=self.win, values=["10", "30", "60", "120"], width=5).pack(side="right")
        ttk.Checkbutton(top, text="Pausar gráfico", variable=self.pause).pack(side="right", padx=8)

        body = ttk.Frame(self.root)
        body.pack(fill="both", expand=True)
        left = ttk.Frame(body)
        left.pack(side="left", fill="both", expand=True)
        right = ttk.Frame(body, padding=4)
        right.pack(side="right", fill="y")

        big = ttk.Frame(left)
        big.pack(fill="x")
        self.big = tk.Label(big, text="---.-", font=("Helvetica", 84, "bold"), fg="#103060")
        self.big.pack(side="left", padx=10)
        sub = ttk.Frame(big)
        sub.pack(side="left")
        tk.Label(sub, text="mmHg", font=("Helvetica", 28)).pack(anchor="w")
        self.small = tk.Label(sub, text="DC - mV   AC - mV", font=("Courier", 11))
        self.small.pack(anchor="w")
        self.fault = tk.Label(sub, text="", font=("Helvetica", 16, "bold"), fg="red")
        self.fault.pack(anchor="w")

        self.fig = Figure(figsize=(7.5, 5.2), dpi=90)
        self.ax1 = self.fig.add_subplot(211)
        self.ax2 = self.fig.add_subplot(212, sharex=self.ax1)
        self.l1, = self.ax1.plot([], [], lw=1, color="#1f4e9c")
        self.l2, = self.ax2.plot([], [], lw=0.8, color="#c0501a")
        self.ax1.set_ylabel("DC [mmHg]")
        self.ax2.set_ylabel("AC [mV]")
        self.ax2.set_xlabel("t [s]")
        for a in (self.ax1, self.ax2):
            a.grid(True, alpha=0.3)
        self.fig.tight_layout()
        self.canvas = FigureCanvasTkAgg(self.fig, master=left)
        self.canvas.get_tk_widget().pack(fill="both", expand=True)

        tk.Button(right, text="PARO TOTAL  (Esc)", bg="#c62828", fg="white",
                  font=("Helvetica", 14, "bold"), command=lambda: self.send("ALLOFF")).pack(fill="x", pady=(0, 4))
        ttk.Button(right, text="Despejar falla", command=lambda: self.send("CLEAR")).pack(fill="x", pady=(0, 6))
        self.pump = ActPanel(right, self, "Bomba", "PUMP", "Duty = % de tiempo energizada", 20000, True)
        self.pump.pack(fill="x", pady=3)
        self.valve = ActPanel(right, self, "Válvula (NA)",
                              "VALVE", "NA: 0 % = abierta (ventea) · 100 % = cerrada (retiene)", 100, False)
        self.valve.pack(fill="x", pady=3)

        cal = ttk.LabelFrame(right, text="Sensor", padding=6)
        cal.pack(fill="x", pady=3)
        ttk.Button(cal, text="Tarar: atmósfera = 0 mmHg", command=self.zero).grid(row=0, column=0, columnspan=3, sticky="we")
        self.pref = tk.StringVar(value="100")
        ttk.Label(cal, text="P ref [mmHg]").grid(row=1, column=0, sticky="e")
        ttk.Entry(cal, textvariable=self.pref, width=7).grid(row=1, column=1)
        ttk.Button(cal, text="Calibrar pendiente", command=self.cal).grid(row=1, column=2, padx=4)
        self.lim = tk.StringVar(value="300")
        ttk.Label(cal, text="Límite [mmHg]").grid(row=2, column=0, sticky="e")
        ttk.Entry(cal, textvariable=self.lim, width=7).grid(row=2, column=1)
        ttk.Button(cal, text="Fijar límite", command=lambda: self.send("LIMIT " + self.lim.get())).grid(row=2, column=2, padx=4)
        self.calinfo = ttk.Label(cal, text="offset - mV · pendiente - mV/mmHg")
        self.calinfo.grid(row=3, column=0, columnspan=3, sticky="w")

        self.log = tk.Text(right, height=7, width=52, state="disabled", font=("Courier", 8))
        self.log.pack(fill="x", pady=3)

    def _ports(self):
        return [p.device for p in serial.tools.list_ports.comports()] + ["SIM"]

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
            if name.upper().startswith("SIM"):
                self.ser = SimPort()
            else:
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
        for d in (self.t, self.p, self.dc, self.ac):
            d.clear()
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
        for _ in range(600):
            try:
                line = self.rx.get_nowait()
            except queue.Empty:
                break
            self.parse(line)
        self.root.after(20, self.poll)

    def parse(self, line):
        try:
            if line.startswith("D,"):
                _, tms, mm, dc, ac = line.split(",")
                tms = float(tms)
                if self.t0 is None:
                    self.t0 = tms
                ts = (tms - self.t0) / 1000.0
                self.t.append(ts)
                self.p.append(float(mm))
                self.dc.append(float(dc))
                self.ac.append(float(ac))
                if self.csv_w:
                    self.csv_w.writerow([time.time(), tms, mm, dc, ac,
                                         self.status.get("pcur", ""), self.status.get("vcur", "")])
            elif line.startswith("S,"):
                f = line.split(",")
                st = self.status
                st.update(fault=f[1], pcur=float(f[4]), vcur=float(f[11]),
                          off=float(f[16]), slope=float(f[17]), limit=float(f[18]))
                self.pump.set_status(int(f[2]), float(f[3]), float(f[4]))
                self.valve.set_status(int(f[9]), float(f[10]), float(f[11]))
                self.fault.config(text="" if f[1] == "OK" else "FALLA: " + f[1])
                self.calinfo.config(text="offset %.1f mV · pendiente %.3f mV/mmHg · límite %.0f" %
                                    (st["off"], st["slope"], st["limit"]))
            elif line.startswith(("I,", "E,")):
                self.logmsg(line)
        except (ValueError, IndexError):
            pass  # basura del bootloader u otra línea corrupta

    def redraw(self):
        self.root.after(100, self.redraw)
        if not self.t:
            return
        recent = list(self.p)[-SAMPLE_HZ:]
        mm = sum(recent) / len(recent)
        self.big.config(text="%6.1f" % mm)
        self.small.config(text="DC %7.1f mV   AC %7.1f mV" % (self.dc[-1], self.ac[-1]))
        if self.pause.get():
            return
        try:
            w = float(self.win.get())
        except ValueError:
            w = 30.0
        w = min(max(w, 2), MAX_WINDOW_S)
        t = np.fromiter(self.t, float, len(self.t))
        p = np.fromiter(self.p, float, len(self.p))
        ac = np.fromiter(self.ac, float, len(self.ac))
        m = t >= t[-1] - w
        t, p, ac = t[m], p[m], ac[m]
        self.l1.set_data(t, p)
        self.l2.set_data(t, ac)
        self.ax1.set_xlim(t[-1] - w, t[-1] + 0.05 * w)
        self.ax1.set_ylim(min(p.min(), 0) - 5, max(p.max(), 20) + 5)
        lo, hi = ac.min(), ac.max()
        mid, half = (lo + hi) / 2, max((hi - lo) / 2 * 1.2, 50)
        self.ax2.set_ylim(mid - half, mid + half)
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
        if pref < 30 or len(self.dc) < SAMPLE_HZ:
            messagebox.showwarning("Calibrar", "Usa una referencia ≥ 30 mmHg y espera 1 s de datos.")
            return
        dcm = sum(list(self.dc)[-SAMPLE_HZ:]) / SAMPLE_HZ
        slope = (dcm - off) / pref
        if not 2 <= slope <= 30:
            messagebox.showwarning("Calibrar", "Pendiente %.2f mV/mmHg fuera de rango; ¿tomaste el cero?" % slope)
            return
        if messagebox.askyesno("Calibrar", "Nueva pendiente: %.3f mV/mmHg. ¿Aplicar?" % slope):
            self.send("CAL %.4f" % slope)

    # ---------------- CSV ----------------
    def toggle_rec(self):
        if self.csv_f:
            self.csv_f.close()
            self.csv_f = self.csv_w = None
            self.rec_btn.config(text="Grabar CSV")
            return
        name = datetime.now().strftime("medicion_%Y%m%d_%H%M%S.csv")
        self.csv_f = open(name, "w", newline="")
        self.csv_w = csv.writer(self.csv_f)
        self.csv_w.writerow(["pc_time", "esp_ms", "mmHg", "dc_mV", "ac_mV", "pump_pct", "valve_pct"])
        self.rec_btn.config(text="Detener (%s)" % name)

    def close(self):
        self.disconnect()
        if self.csv_f:
            self.csv_f.close()
        self.root.destroy()


if __name__ == "__main__":
    root = tk.Tk()
    App(root)
    root.mainloop()