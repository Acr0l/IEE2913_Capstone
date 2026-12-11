"""sintetico.py - Sesion SINTETICA de produccion (.BIN identico en formato al de la SD) con verdad conocida.

Sirve para probar el offline sin el equipo y para ver el informe:
    python -m offline sintetico demo/S.BIN --min 20
    python -m offline analizar demo/S.BIN --out demo/informe

Contenido (minutos desde el inicio, con --min 20):
    ECG 250 Hz con FC que cambia (70 -> 105 -> 75 lpm) y latidos con P-QRS-T;
    5-9   ruido muscular y deriva respiratoria (calidad aceptable/baja);
    10-11 artefactos de movimiento (escalones grandes);
    12    30 s con electrodo suelto (salida al riel y bit de electrodo suelto);
    13    5 s sin dato (bloque perdido);
    presion: ciclos a los 2, 8 y 15 min con una envolvente conocida (PAM 95, cruce 0,5 a 125 y cruce 0,7 a 78 mmHg),
    pulso con onda dicrota y desinflado a 3 mmHg/s; el tercer ciclo se aborta en el inflado.
Los eventos del Holter (inicio/fin de ciclo y PAM/PAS/PAD) se escriben con SU metodo (0,70 / 0,65) sobre la misma
envolvente, como haria el firmware.
"""
import json
import os

import numpy as np

from .datos import FS, PRS_FS, hb

ECG_MID = 8192.0
MV_PER_CODE = 0.219727
MMHG_PER_CODE = MV_PER_CODE / 8.3333
ZERO_CODE = 868.4
ENV = dict(pam=95.0, pas=125.0, pad=78.0)                 # cruces 0,5 / 0,7 (metodo de Yang)
_SH = (ENV["pas"] - ENV["pam"]) / np.sqrt(np.log(2.0))
_SL = (ENV["pam"] - ENV["pad"]) / np.sqrt(np.log(1 / 0.7))
HOLTER = dict(pam=95.0, pas=ENV["pam"] + _SH * np.sqrt(np.log(1 / 0.70)),
              pad=ENV["pam"] - _SL * np.sqrt(np.log(1 / 0.65)))


def envolvente(P):
    P = np.asarray(P, float)
    return np.where(P >= ENV["pam"], np.exp(-((P - ENV["pam"]) / _SH) ** 2), np.exp(-((ENV["pam"] - P) / _SL) ** 2))


def _latido(t):
    g = lambda mu, sd, a: a * np.exp(-0.5 * ((t - mu) / sd) ** 2)
    return (g(-0.16, 0.025, 40) + g(-0.025, 0.008, -60) + g(0.0, 0.010, 450) + g(0.025, 0.008, -90)
            + g(0.22, 0.045, 110))


def _fc(t_s, n_min):
    f = np.interp(t_s / 60.0, [0, 4, 6, 9, 11, max(n_min, 12)], [70, 72, 105, 100, 75, 72])
    return f


def ecg(n_min, rng):
    n = int(n_min * 60 * FS)
    t = np.arange(n) / FS
    r, pos = [], 0.5 * FS
    while pos < n - FS:
        r.append(int(round(pos)))
        pos += 60.0 / _fc(pos / FS, n_min) * FS * (1 + 0.03 * rng.uniform(-1, 1))
    r = np.array(r, int)
    x = np.zeros(n)
    tt = np.arange(-int(0.3 * FS), int(0.5 * FS)) / FS
    shape = _latido(tt)
    for i in r:
        a = i - int(0.3 * FS)
        sa, sb = max(0, a), min(n, a + len(tt))
        x[sa:sb] += shape[sa - a:sb - a]
    x += 6 * rng.standard_normal(n)
    m = lambda a, b: (t >= a * 60) & (t < b * 60)
    ruido = m(5, 9)
    x[ruido] += 70 * rng.standard_normal(ruido.sum()) + 250 * np.sin(2 * np.pi * 0.3 * t[ruido])
    mov = m(10, 11)
    for i0 in np.flatnonzero(mov)[::int(1.3 * FS)]:
        x[i0:i0 + 2 * FS] += rng.uniform(-1500, 1500) * np.exp(-np.arange(min(2 * FS, n - i0)) / (0.3 * FS))
    code = ECG_MID + x
    suelto = (t >= 12 * 60) & (t < 12 * 60 + 30)
    code[suelto] = 16383
    code[(t >= 13 * 60) & (t < 13 * 60 + 5)] = np.nan
    # el detector del Holter: marca las R verdaderas salvo en el ruido/movimiento, donde pierde algunas
    rm = np.zeros(n, bool)
    for i in r:
        if not suelto[i] and not np.isnan(code[i]) and not ((ruido[i] or mov[i]) and rng.random() < 0.2):
            rm[i] = True
    return code, suelto, rm, r


def ciclo_presion(t0_s, hr, rng, p_top=170.0, abortar=False):
    """(idx0, dc, ac) de un ciclo: auto-cero 1 s, inflado, retencion, desinflado a 3 mmHg/s con pulsos, vaciado."""
    p = [np.zeros(PRS_FS)]
    if abortar:
        p.append(np.linspace(0, 100, int(100 / 15.0 * PRS_FS)))
        p.append(np.maximum(100 - 60.0 * np.arange(1, 3 * PRS_FS) / PRS_FS, 0))
        mmhg = np.concatenate(p)
    else:
        p.append(np.linspace(0, p_top, int(p_top / 15.0 * PRS_FS)))
        p.append(np.full(3 * PRS_FS, p_top))
        tt = np.arange(0, 80, 1.0 / PRS_FS)
        base = p_top - np.where(tt < 3, 3.0 * tt ** 2 / 6.0, 3.0 * (tt - 1.5))
        base = base[: np.argmax(base < 35.0) + 1]
        tt = tt[:len(base)]
        fase = (tt * hr / 60.0) % 1.0
        onda = np.exp(-((fase - 0.15) / 0.07) ** 2) + 0.35 * np.exp(-((fase - 0.45) / 0.08) ** 2)
        onda = (onda - onda.min()) / (onda.max() - onda.min())
        osc = 1.6 * envolvente(base) * onda
        p.append(base + osc)
        p.append(np.maximum(base[-1] - 60.0 * np.arange(1, 3 * PRS_FS) / PRS_FS, 0))
        mmhg = np.concatenate(p)
    mmhg = mmhg + 0.17 * rng.standard_normal(len(mmhg))
    dc = ZERO_CODE + mmhg / MMHG_PER_CODE
    ac = 8000 + 54.3 * np.r_[0, np.diff(mmhg)] * 10
    idx0 = int(round(t0_s * PRS_FS)) * (FS // PRS_FS)
    return idx0, dc, ac, len(mmhg) / PRS_FS


def generar(ruta, n_min=20, semilla=0):
    rng = np.random.default_rng(semilla)
    w = hb.Writer()
    w.header()
    code, suelto, rm, r = ecg(n_min, rng)
    w.ecg(code, leadoff=suelto, rmark=rm, settling_until=2 * FS)
    eventos, verdad_ciclos = [], []
    for k, (t_min, abort) in enumerate([(2, False), (8, False), (15, True)]):
        if t_min * 60 + 90 > n_min * 60:
            continue
        t0 = t_min * 60.0
        hr = float(_fc(t0 + 40, n_min))
        idx0, dc, ac, dur = ciclo_presion(t0, hr, rng, abortar=abort)
        w.pressure(idx0, dc, ac)
        eventos.append((t0, 11, 1, (1700, 740, 0)))
        if abort:
            eventos.append((t0 + dur - 2, 7, 4, (2, 1000, int(dur * 10))))
            eventos.append((t0 + dur, 12, 1, (int(dur * 10), 0, 1700)))
        else:
            eventos.append((t0 + dur, 3, 0, tuple(int(round(HOLTER[x] * 10)) for x in ("pam", "pas", "pad"))))
            eventos.append((t0 + dur, 12, 3, (int(dur * 10), 300, 1700)))
        verdad_ciclos.append(dict(t0=t0, abortado=abort, hr=hr))
    w.events(sorted(eventos, key=lambda e: e[0]))
    w.close(end_s=int(n_min * 60))
    os.makedirs(os.path.dirname(os.path.abspath(ruta)), exist_ok=True)
    w.save(ruta)
    verdad = dict(r=r.tolist(), ciclos=verdad_ciclos, yang=ENV, holter={k: float(v) for k, v in HOLTER.items()},
                  n_min=n_min)
    with open(os.path.splitext(ruta)[0] + "_verdad.json", "w") as f:
        json.dump(verdad, f)
    return verdad
