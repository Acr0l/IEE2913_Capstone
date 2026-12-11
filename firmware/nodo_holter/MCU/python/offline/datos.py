"""datos.py - Una sesion del Holter (.BIN de la microSD o exportado del navegador) lista para el analisis offline.

Lee con validacion/holter_bin.py (que valida sincronia y CRC con read_holter.py, el lector de referencia) y agrega lo
que el offline necesita, sin exigir el build de prueba:
    - ECG en una grilla continua de 250 Hz desde la muestra 0 de la sesion (NaN = sin dato), en mV en el pin del ADC
      y, con la ganancia del AD8232, en mV en los electrodos;
    - mascara de muestras no utilizables (sin dato, electrodo suelto, ADC saturado) y las marcas de latido del Holter;
    - ciclos de presion en mmHg, cada uno con SU cero (las primeras 50 muestras grabadas de cada ciclo son la ventana
      de auto-cero del firmware, run_autozero_phase en nibp_control.c), y el resultado que informo el Holter.
"""
import os
import sys
from dataclasses import dataclass, field

import numpy as np

_PY = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
for _p in (_PY, os.path.join(_PY, "validacion")):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import holter_bin as hb  # noqa: E402
import read_holter as rh  # noqa: E402

FS = hb.FS                       # 250 Hz
PRS_FS = FS // hb.PRS_DECIM      # 50 Hz
SAT_LOW, SAT_HIGH = 682, 14336   # umbrales de saturacion del firmware (ecg_analysis.c)
GANANCIA_AD8232 = 1100.0         # configuracion de referencia; pasar la real con --ganancia-ecg si cambia
ZERO_N = 50                      # muestras de la ventana de auto-cero grabadas al inicio de cada ciclo
CYCLE_GAP_S = 5.0                # mas de esto sin muestras de presion = otro ciclo

EVT_NIBP, EVT_NIBP_INVALID, EVT_ABORT, EVT_CYCLE_START, EVT_CYCLE_END = 3, 6, 7, 11, 12


@dataclass
class Ciclo:
    n: int                        # 1, 2, ... en orden de la sesion
    t0: float                     # s desde el inicio de la sesion (primera muestra del ciclo)
    t: np.ndarray                 # s desde el inicio de la sesion, 50 Hz
    mmhg: np.ndarray              # presion de manga con el cero del ciclo
    ac: np.ndarray                # canal AC del hardware (codigos crudos)
    cero_codigo: float
    sigma_cero_mmhg: float
    huecos: int                   # cortes dentro del ciclo (muestras de presion perdidas)
    holter: dict = field(default_factory=dict)   # lo que informo el Holter: resultado, pas, pad, pam


@dataclass
class Sesion:
    ruta: str
    encabezado: dict
    cierre: dict
    ecg_codigo: np.ndarray        # float64 por muestra (NaN = sin dato)
    ecg_mv_pin: np.ndarray        # mV en el pin del ADC
    ecg_mv: np.ndarray            # mV en los electrodos (ganancia del AD8232 descontada)
    suelto: np.ndarray            # bool, electrodo suelto
    saturado: np.ndarray          # bool
    latido_holter: np.ndarray     # bool, latido marcado por el detector del Holter (formato v4)
    estabilizando: np.ndarray     # bool
    ciclos: list
    eventos: list                 # [(t_rel_s, kind, code, (a, b, c))]
    tramas_danadas: int
    ganancia: float

    @property
    def n(self):
        return len(self.ecg_codigo)

    @property
    def duracion_s(self):
        return self.n / FS

    @property
    def inicio_epoch(self):
        return self.encabezado["start_epoch"]

    @property
    def invalido(self):
        """Muestras donde no se busca latido: sin dato, electrodo suelto o saturacion."""
        return np.isnan(self.ecg_codigo) | self.suelto | self.saturado

    def hora(self, t_rel_s):
        """Hora local HH:MM:SS de un instante de la sesion (el RTC guarda la hora local como epoch ingenuo)."""
        return rh.fmt_t(int(self.inicio_epoch + t_rel_s))[11:]

    def eventos_de(self, kind, code=None):
        return [e for e in self.eventos if e[1] == kind and (code is None or e[2] == code)]


def cargar(ruta, ganancia=GANANCIA_AD8232):
    s = hb.load(ruta)
    code = s.ecg_code
    mv_pin = code * s.mv_per_code
    sat = ~np.isnan(code) & ((code <= SAT_LOW) | (code >= SAT_HIGH))
    ses = Sesion(ruta=ruta, encabezado=s.header, cierre=s.close, ecg_codigo=code, ecg_mv_pin=mv_pin,
                 ecg_mv=mv_pin / ganancia, suelto=s.ecg_leadoff, saturado=sat, latido_holter=s.ecg_rmark,
                 estabilizando=s.ecg_settling, ciclos=[], eventos=s.events, tramas_danadas=s.bad_frames,
                 ganancia=ganancia)
    ses.ciclos = _ciclos(s, ses)
    return ses


def _ciclos(s, ses):
    idx = s.prs_idx
    if len(idx) == 0:
        return []
    cut = np.flatnonzero(np.diff(idx) > CYCLE_GAP_S * FS) + 1
    bounds = np.r_[0, cut, len(idx)]
    k = s.prs_mmhg_per_code
    out = []
    for n, (a, b) in enumerate(zip(bounds[:-1], bounds[1:]), 1):
        t = idx[a:b] / float(FS)
        dc, ac = s.prs_dc[a:b], s.prs_ac[a:b]
        nz = min(ZERO_N, b - a)
        zero = float(np.mean(dc[:nz]))
        sig = float(np.std(dc[:nz], ddof=1) * k) if nz > 1 else float("nan")
        huecos = int(np.sum(np.diff(idx[a:b]) > hb.PRS_DECIM))
        c = Ciclo(n=n, t0=float(t[0]), t=t, mmhg=(dc - zero) * k, ac=ac, cero_codigo=zero, sigma_cero_mmhg=sig,
                  huecos=huecos)
        c.holter = _resultado_holter(ses, float(t[0]), float(t[-1]))
        out.append(c)
    return out


def _resultado_holter(ses, t0, t1):
    """Lo que el Holter registro para el ciclo que va de t0 a t1 (eventos con resolucion de 1 s)."""
    ok = lambda e: t0 - 2 <= e[0] <= t1 + 30
    r = {"resultado": None, "pas": None, "pad": None, "pam": None, "motivo": None}
    fin = [e for e in ses.eventos_de(EVT_CYCLE_END) if ok(e)]
    if fin:
        r["resultado"] = rh.OUTCOME.get(fin[0][2], str(fin[0][2]))
    val = [e for e in ses.eventos_de(EVT_NIBP) if ok(e)]
    if val:
        a, b, c = val[0][3]
        r.update(pam=a / 10.0, pas=b / 10.0, pad=c / 10.0)
    inv = [e for e in ses.eventos_de(EVT_NIBP_INVALID) if ok(e)]
    if inv:
        r["motivo"] = rh.EST_STATUS.get(inv[0][2], str(inv[0][2]))
    ab = [e for e in ses.eventos_de(EVT_ABORT) if ok(e)]
    if ab:
        r["motivo"] = "aborto: " + rh.ABORT.get(ab[0][2], str(ab[0][2]))
    return r


def tramos_validos(mask_valido, min_muestras):
    """[(a, b)] de tramos contiguos donde mask_valido es True y duran al menos min_muestras."""
    m = np.asarray(mask_valido, bool)
    edges = np.flatnonzero(np.diff(np.r_[0, m.astype(np.int8), 0]))
    return [(int(a), int(b)) for a, b in zip(edges[0::2], edges[1::2]) if b - a >= min_muestras]
