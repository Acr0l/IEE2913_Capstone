#!/usr/bin/env python3
"""Estimación oscilométrica de PAS / PAD / PAM a partir de un examen del banco de presión.

Método de amplitud máxima con razones fijas (fixed-ratio):
  1. Se toma el último tramo de desinflado (fase 3) del registro.
  2. Oscilaciones = presión de manga pasada por un pasa-banda 0.5-5 Hz (fase cero). Quita la rampa
     de desinflado y el rizado del PWM de la válvula (10 Hz y armónicos).
  3. Se estima el periodo cardíaco por autocorrelación y se detecta un pico por latido.
     Amplitud de cada latido = pico - valle previo; presión de manga = DC filtrada < 0.5 Hz en el pico.
  4. Se rechazan artefactos (filtro de Hampel) y se suaviza la envolvente (media móvil de 3 latidos).
  5. PAM = presión en el máximo de la envolvente A_max.
     PAS = presión (> PAM) donde la envolvente cae a K_SIS * A_max.
     PAD = presión (< PAM) donde la envolvente cae a K_DIA * A_max.
     Se interpola linealmente entre los dos latidos que cruzan el umbral.

Uso como script:
    python oscilometria.py examen_20261023_180558.csv [otro.csv ...] [--senal dc|ac] [--ks 0.55] [--kd 0.85] [--plot]
Uso desde el panel (presion.py):  estimar(t, mmHg, fase) -> Resultado
"""
import argparse
import csv
from dataclasses import dataclass, field

import numpy as np
from scipy import signal

FS = 200
K_SIS = 0.55          # razón sistólica  (literatura: 0.45-0.65)
K_DIA = 0.85          # razón diastólica (literatura: 0.70-0.85)
BANDA_HZ = (0.5, 5.0)
FC_RANGO_LPM = (40, 180)
RECORTE_INI_S = 2.0   # transitorio al abrir la válvula: se descarta entre RECORTE_INI_S y RECORTE_MAX_S
RECORTE_MAX_S = 8.0   # según cuánto tarda en estabilizarse la tasa de desinflado
SUAVIZADO = 3         # latidos en la media móvil de la envolvente
CONTRASTE_MIN = 1.8   # A_max / mediana de la envolvente; menos = no hay máximo claro
PULSO_MIN_MMHG = 15   # PAS - PAD menor que esto no es fisiológico
RECORTE_FIN_S = 0.3


@dataclass
class Resultado:
    ok: bool = False
    motivo: str = ""
    pas: float = float("nan")
    pad: float = float("nan")
    pam: float = float("nan")
    fc: float = float("nan")           # latidos por minuto
    a_max: float = float("nan")
    contraste: float = float("nan")    # A_max / mediana de la envolvente
    k_sis: float = K_SIS
    k_dia: float = K_DIA
    unidad: str = "mmHg"               # unidad de la amplitud de oscilación
    # datos para graficar / depurar
    t_seg: np.ndarray = field(default_factory=lambda: np.empty(0))
    p_seg: np.ndarray = field(default_factory=lambda: np.empty(0))
    osc_seg: np.ndarray = field(default_factory=lambda: np.empty(0))
    i_pico: np.ndarray = field(default_factory=lambda: np.empty(0, int))
    i_valle: np.ndarray = field(default_factory=lambda: np.empty(0, int))
    p_lat: np.ndarray = field(default_factory=lambda: np.empty(0))
    a_lat: np.ndarray = field(default_factory=lambda: np.empty(0))
    artefacto: np.ndarray = field(default_factory=lambda: np.empty(0, bool))
    a_env: np.ndarray = field(default_factory=lambda: np.empty(0))


def tramo_desinflado(fase):
    """(i0, i1) del último tramo contiguo con fase == 3 (i1 inclusive), o None."""
    idx = np.where(np.asarray(fase) == 3)[0]
    if not len(idx):
        return None
    brk = np.where(np.diff(idx) > 1)[0]
    return (idx[brk[-1] + 1] if len(brk) else idx[0]), idx[-1]


def _periodo_latido(x, fs):
    """Periodo cardíaco [s] por autocorrelación de la señal de oscilaciones.
    Toma el primer máximo local que llegue al 60 % del mayor: así no se queda con 2T
    (subarmónico) cuando latidos alternos se parecen más entre sí. Se usa solo la ventana de
    12 s con más pulso (cerca de la PAM); se mide con la mediana de |x| para que un artefacto
    de movimiento no se lleve la ventana."""
    n = int(12 * fs)
    if len(x) > n:
        ks = range(0, len(x) - n + 1, max(1, fs // 2))
        k0 = max(ks, key=lambda k: np.median(np.abs(x[k:k + n])))
        x = x[k0:k0 + n]
    x = x - x.mean()
    ac = signal.correlate(x, x, mode="full", method="fft")[len(x) - 1:]
    lo, hi = int(fs * 60 / FC_RANGO_LPM[1]), int(fs * 60 / FC_RANGO_LPM[0])
    if hi >= len(ac):
        return None
    w = ac[lo:hi]
    pk, _ = signal.find_peaks(w)
    if not len(pk):
        return (lo + int(np.argmax(w))) / fs
    best = w[pk].max()
    k = pk[np.argmax(w[pk] >= 0.6 * best)]
    return (lo + k) / fs


def _inicio_estable(p, fs):
    """Muestras a descartar al inicio del desinflado: el escalón al abrir la válvula y el
    acomodo del PID hacen que la pasa-banda vea un transitorio que no es pulso. Se espera
    a que la tasa de bajada quede dentro de ±50 % de la mediana, más 1 s de margen."""
    rate = np.gradient(p) * fs
    med = np.median(rate[len(rate) // 3:])
    lejos = np.where(np.abs(rate[:int(RECORTE_MAX_S * fs)] - med) > 0.5 * abs(med))[0]
    k = (lejos[-1] if len(lejos) else 0) + int(1.0 * fs)
    return int(np.clip(k, RECORTE_INI_S * fs, RECORTE_MAX_S * fs))


def _hampel(a, medio=5, n_sigma=3.0):
    """Marca como artefacto los latidos que se alejan > n_sigma de la mediana local."""
    bad = np.zeros(len(a), bool)
    for i in range(len(a)):
        w = a[max(0, i - medio):i + medio + 1]
        med = np.median(w)
        mad = 1.4826 * np.median(np.abs(w - med))
        if mad > 0 and abs(a[i] - med) > n_sigma * mad:
            bad[i] = True
    return bad


def _cruce(p, env, i_max, umbral, paso):
    """Recorre la envolvente desde i_max en dirección `paso` (-1 = hacia presiones más altas,
    porque el desinflado avanza de alta a baja presión) hasta caer bajo `umbral`.
    Devuelve la presión interpolada o NaN si no cruza."""
    i = i_max
    while 0 <= i + paso < len(env):
        j = i + paso
        if env[j] < umbral:
            f = (env[i] - umbral) / (env[i] - env[j])
            return p[i] + f * (p[j] - p[i])
        i = j
    return float("nan")


def estimar(t, mmhg, fase, osc=None, fs=FS, k_sis=K_SIS, k_dia=K_DIA, suavizado=SUAVIZADO, unidad="mmHg"):
    """t [s], mmhg (presión de manga cruda), fase (0-5) del registro completo.
    osc: señal de la que se sacan las oscilaciones (por defecto la misma presión DC; se puede
    pasar el canal AC en mV)."""
    r = Resultado(k_sis=k_sis, k_dia=k_dia, unidad=unidad)
    t, mmhg, fase = (np.asarray(v, float) for v in (t, mmhg, fase))
    osc = mmhg if osc is None else np.asarray(osc, float)
    seg = tramo_desinflado(fase)
    if seg is None:
        r.motivo = "sin fase de desinflado"
        return r
    i0, i1 = seg
    i1 -= int(RECORTE_FIN_S * fs)
    if i1 - i0 < 10 * fs:
        r.motivo = "desinflado demasiado corto (< 10 s)"
        return r

    # filtrar el registro completo (fase cero) y luego recortar: evita el transitorio de borde
    sos_bp = signal.butter(4, BANDA_HZ, "band", fs=fs, output="sos")
    sos_lp = signal.butter(2, BANDA_HZ[0], "low", fs=fs, output="sos")
    x = signal.sosfiltfilt(sos_bp, osc)
    p = signal.sosfiltfilt(sos_lp, mmhg)
    i0 += _inicio_estable(p[i0:i1 + 1], fs)
    x, p = x[i0:i1 + 1], p[i0:i1 + 1]
    r.t_seg, r.p_seg, r.osc_seg = t[i0:i1 + 1], p, x

    T = _periodo_latido(x, fs)
    if T is None:
        r.motivo = "no se pudo estimar el ritmo cardíaco"
        return r
    win = int(0.6 * T * fs)
    pk, _ = signal.find_peaks(x, distance=max(1, int(0.65 * T * fs)))
    pk = pk[pk >= win]                        # el primer pico necesita un valle previo
    if len(pk) < 8:
        r.motivo = "muy pocos latidos detectados (%d)" % len(pk)
        return r
    va = np.array([k - win + int(np.argmin(x[k - win:k + 1])) for k in pk])
    a = x[pk] - x[va]
    bad = _hampel(a)
    r.i_pico, r.i_valle, r.p_lat, r.a_lat, r.artefacto = pk, va, p[pk], a, bad

    ok = ~bad
    pl, al = p[pk][ok], a[ok]
    h = suavizado // 2                        # media móvil centrada; en los bordes, ventana recortada
    env = np.array([al[max(0, i - h):i + h + 1].mean() for i in range(len(al))])
    a_env = np.full(len(a), np.nan)
    a_env[ok] = env
    r.a_env = a_env

    im = int(np.argmax(env))
    r.a_max = float(env[im])
    r.pam = float(pl[im])
    r.pas = _cruce(pl, env, im, k_sis * r.a_max, -1)
    r.pad = _cruce(pl, env, im, k_dia * r.a_max, +1)
    iv = np.diff(t[pk][ok])
    iv = iv[(iv > 0.6 * T) & (iv < 1.6 * T)]
    r.fc = float(60.0 / np.median(iv)) if len(iv) else 60.0 / T

    r.contraste = r.a_max / float(np.median(env))
    if r.contraste < CONTRASTE_MIN:
        r.motivo = "envolvente sin máximo claro (contraste %.1f): ¿brazo en la manga? ¿ruido?" % r.contraste
    elif im == 0:
        r.motivo = "máximo al inicio del desinflado: inflar a más presión"
    elif im == len(env) - 1:
        r.motivo = "máximo al final del desinflado: bajar la presión de término"
    elif np.isnan(r.pas):
        r.motivo = "la envolvente no cae a %.2f·A_max sobre la PAM: inflar a más presión" % k_sis
    elif np.isnan(r.pad):
        r.motivo = "la envolvente no cae a %.2f·A_max bajo la PAM: bajar la presión de término" % k_dia
    elif r.pas - r.pad < PULSO_MIN_MMHG:
        r.motivo = "presión de pulso %.0f mmHg: improbable; ¿oscilación del control en vez de pulso?" % (
            r.pas - r.pad)
    else:
        r.ok = True
    return r


def resumen(r):
    f = lambda v: "--" if np.isnan(v) else "%.0f" % v
    s = "PAS %s · PAD %s · PAM %s mmHg · FC %s lpm" % (f(r.pas), f(r.pad), f(r.pam), f(r.fc))
    if len(r.a_lat):
        s += "\n%d latidos (%d artefactos) · A_max %.2f %s · contraste %.1f" % (
            len(r.a_lat), int(r.artefacto.sum()), r.a_max, r.unidad, r.contraste)
    if r.motivo:
        s += "\nAviso: " + r.motivo
    return s


def graficar(r, fig, titulo=""):
    """Dibuja oscilaciones vs tiempo y envolvente vs presión en una Figure de matplotlib."""
    fig.clear()
    ax1, ax2 = fig.subplots(2, 1, gridspec_kw={"height_ratios": [1, 1.2]})
    if not len(r.t_seg):
        ax1.text(0.5, 0.5, r.motivo or "sin datos", ha="center", transform=ax1.transAxes)
        return
    ax1.plot(r.t_seg, r.osc_seg, lw=0.7, color="#1f4e9c")
    if len(r.i_pico):
        good = ~r.artefacto
        ax1.plot(r.t_seg[r.i_pico[good]], r.osc_seg[r.i_pico[good]], "v", ms=4, color="#2e7d32")
        ax1.plot(r.t_seg[r.i_valle[good]], r.osc_seg[r.i_valle[good]], "^", ms=4, color="#6a1b9a")
        ax1.plot(r.t_seg[r.i_pico[~good]], r.osc_seg[r.i_pico[~good]], "x", ms=7, color="#c62828")
    ax1.set_xlabel("t [s]")
    ax1.set_ylabel("oscilación [%s]" % r.unidad)
    tw = ax1.twinx()
    tw.plot(r.t_seg, r.p_seg, lw=0.8, color="#888")
    tw.set_ylabel("manga [mmHg]")
    ax1.grid(True, alpha=0.3)
    if titulo:
        ax1.set_title(titulo, fontsize=9)

    if len(r.a_lat):
        good = ~r.artefacto
        ax2.plot(r.p_lat[good], r.a_lat[good], "o", ms=3, color="#90a4c8", label="latidos")
        ax2.plot(r.p_lat[~good], r.a_lat[~good], "x", ms=6, color="#c62828", label="artefactos")
        ax2.plot(r.p_lat[good], r.a_env[good], "-", lw=1.4, color="#1f4e9c", label="envolvente")
        for v, k, c, lab in ((r.pas, r.k_sis, "#c62828", "PAS"), (r.pad, r.k_dia, "#00695c", "PAD"),
                             (r.pam, 1.0, "#000", "PAM")):
            if not np.isnan(v):
                ax2.axvline(v, color=c, lw=1, ls="--")
                ax2.axhline(k * r.a_max, color=c, lw=0.6, ls=":")
                ax2.text(v, 1.0, " %s %.0f" % (lab, v), color=c, transform=ax2.get_xaxis_transform(),
                         va="bottom", fontsize=9, fontweight="bold")
        ax2.invert_xaxis()      # el desinflado va de izquierda (alta) a derecha (baja)
        ax2.legend(fontsize=8, loc="upper left")
    ax2.set_xlabel("presión de manga [mmHg]")
    ax2.set_ylabel("amplitud [%s]" % r.unidad)
    ax2.grid(True, alpha=0.3)
    fig.tight_layout()


def cargar_csv(path):
    """Lee un CSV grabado por presion.py. Devuelve dict de columnas como arreglos."""
    with open(path, newline="") as fh:
        rd = csv.DictReader(fh)
        rows = list(rd)
    cols = {}
    for k in rows[0].keys() if rows else []:
        cols[k] = np.array([float(x[k]) if x[k] != "" else np.nan for x in rows])
    return cols


def estimar_csv(path, senal="dc", **kw):
    d = cargar_csv(path)
    if not d:
        r = Resultado()
        r.motivo = "CSV vacío"
        return r
    osc, unidad = (d["ac_mV_crudo"], "mV") if senal == "ac" else (None, "mmHg")
    return estimar(d["t_s"], d["mmHg_crudo"], d["fase"], osc=osc, unidad=unidad, **kw)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("csv", nargs="+")
    ap.add_argument("--senal", choices=["dc", "ac"], default="dc",
                    help="dc: oscilaciones desde la presión (por defecto); ac: canal AC acondicionado")
    ap.add_argument("--ks", type=float, default=K_SIS, help="razón sistólica (def. %.2f)" % K_SIS)
    ap.add_argument("--kd", type=float, default=K_DIA, help="razón diastólica (def. %.2f)" % K_DIA)
    ap.add_argument("--plot", action="store_true", help="mostrar el gráfico de cada examen")
    args = ap.parse_args()
    for path in args.csv:
        res = estimar_csv(path, args.senal, k_sis=args.ks, k_dia=args.kd)
        print("== %s\n%s" % (path, resumen(res)))
        if args.plot:
            import matplotlib.pyplot as plt
            fg = plt.figure(figsize=(9, 7))
            graficar(res, fg, path)
            plt.show()
