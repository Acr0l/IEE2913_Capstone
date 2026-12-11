"""ecg.py - Filtrado, deteccion de ondas R (detector de base) y frecuencia cardiaca, offline.

Filtro (I1, OFF-2; Dobrev et al. 2025 para la banda, Holgado-Cuadrado et al. 2023 para el Butterworth):
    pasa-banda Butterworth de 5.o orden, 0,5-40 Hz, aplicado en ida y vuelta (fase cero). scipy disena el pasa-banda
    de orden 5 como 10 polos; la doble pasada duplica la atenuacion y deja la fase en cero. Se aplica por tramos
    contiguos con dato: un hueco no contamina lo que lo rodea.

Detector de base: Pan-Tompkins (validacion/ecg_snr.py, el mismo que mide la SNR del informe). Es el detector de
referencia mientras la CNN (cnn.py) no tenga pesos entrenados con datos del equipo, y el que se usa para proponer
etiquetas candidatas. Se corre por bloques de 5 min con 5 s de traslape para que una sesion de 24 h no tenga costo
cuadratico en la busqueda hacia atras.

FC (I1): RR_i = (n_{i+1} - n_i) / fs y FC_i = 60 / RR_i, solo entre latidos consecutivos de una misma ventana
utilizable (los RR que cruzan una ventana inaceptable o un hueco no se calculan), entre 25 y 220 lpm y a menos de
30 % de la mediana de los 9 RR vecinos.
"""
import numpy as np
from scipy import signal

from .datos import FS, tramos_validos

import ecg_snr  # validacion/ (datos.py lo deja en sys.path)

BANDA = (0.5, 40.0)
ORDEN = 5
_SOS = signal.butter(ORDEN, BANDA, btype="bandpass", fs=FS, output="sos")
MIN_TRAMO_S = 3.0
RR_MIN_S, RR_MAX_S = 60.0 / 220.0, 60.0 / 25.0      # FC fisiologica aceptada: 25-220 lpm
BLOQUE_S, TRASLAPE_S = 300.0, 5.0
RR_TOL = 0.30


def filtrar(x, sos=_SOS):
    """Pasa-banda de fase cero por tramos sin NaN de al menos MIN_TRAMO_S; fuera de ellos queda NaN."""
    x = np.asarray(x, float)
    y = np.full_like(x, np.nan)
    for a, b in tramos_validos(~np.isnan(x), int(MIN_TRAMO_S * FS)):
        y[a:b] = signal.sosfiltfilt(sos, x[a:b] - np.mean(x[a:b]))
    return y


def detectar_pan_tompkins(xf, invalido):
    """Indices de las R sobre la senal filtrada, por bloques con traslape (resultado unico y ordenado)."""
    n = len(xf)
    blk, ov = int(BLOQUE_S * FS), int(TRASLAPE_S * FS)
    out = []
    for a in range(0, n, blk):
        lo, hi = max(0, a - ov), min(n, a + blk + ov)
        r = ecg_snr.detect_r(xf[lo:hi], invalido[lo:hi]) + lo
        out.append(r[(r >= a) & (r < min(n, a + blk))])
    r = np.concatenate(out) if out else np.zeros(0, int)
    return _sin_duplicados(r, xf)


def _sin_duplicados(r, xf, min_s=0.2):
    if len(r) == 0:
        return r.astype(int)
    r = np.unique(r.astype(int))
    keep = [int(r[0])]
    for v in r[1:]:
        v = int(v)
        if v - keep[-1] < int(min_s * FS):
            if abs(np.nan_to_num(xf[v])) > abs(np.nan_to_num(xf[keep[-1]])):
                keep[-1] = v
        else:
            keep.append(v)
    return np.array(keep, int)


def rr_y_fc(r, utilizable):
    """RR (s) y FC (lpm) entre latidos consecutivos. utilizable: bool por muestra (ventana buena/aceptable sin
    hueco). Devuelve (t_s del segundo latido, rr_s, fc_lpm) solo de los pares validos."""
    r = np.asarray(r, int)
    if len(r) < 2:
        z = np.zeros(0)
        return z, z, z
    a, b = r[:-1], r[1:]
    rr = (b - a) / FS
    cum = np.r_[0, np.cumsum(~np.asarray(utilizable, bool))]
    limpio = (cum[b + 1] - cum[a]) == 0                    # ningun punto no utilizable entre los dos latidos
    ok = limpio & (rr >= RR_MIN_S) & (rr <= RR_MAX_S)
    ok &= ~rr_atipicos(rr, ok)
    return b[ok] / FS, rr[ok], 60.0 / rr[ok]


def rr_atipicos(rr, ok, vecinos=9, tol=RR_TOL):
    """RR que se alejan mas de tol (fraccion) de la mediana de sus `vecinos` RR validos: latido perdido, latido
    falso o artefacto. Es el filtro habitual antes de calcular estadisticos de FC; tambien saca extrasistoles, lo
    que esta bien para un resumen de FC no diagnostico."""
    out = np.zeros(len(rr), bool)
    idx = np.flatnonzero(ok)
    if len(idx) < 3:
        return out
    v = rr[idx]
    h = vecinos // 2
    for k in range(len(v)):
        ref = np.median(v[max(0, k - h):k + h + 1])
        if abs(v[k] - ref) > tol * ref:
            out[idx[k]] = True
    return out


def resumen_fc(t, fc, ventana_s=60.0):
    """Estadisticos de FC. La max/min se toman sobre medianas de ventana_s (una FC instantanea aislada no define el
    maximo de la sesion)."""
    if len(fc) == 0:
        return dict(fc_media=np.nan, fc_mediana=np.nan, fc_max=np.nan, fc_min=np.nan, fc_max_t=np.nan,
                    fc_min_t=np.nan, latidos_con_fc=0)
    bins = np.floor(t / ventana_s).astype(int)
    med = {}
    for k in np.unique(bins):
        m = bins == k
        if m.sum() >= 5:
            med[k] = float(np.median(fc[m]))
    res = dict(fc_media=float(np.mean(fc)), fc_mediana=float(np.median(fc)), latidos_con_fc=int(len(fc)))
    if med:
        kmax = max(med, key=med.get)
        kmin = min(med, key=med.get)
        res.update(fc_max=med[kmax], fc_max_t=(kmax + 0.5) * ventana_s, fc_min=med[kmin], fc_min_t=(kmin + 0.5) * ventana_s)
    else:
        res.update(fc_max=float(np.max(fc)), fc_min=float(np.min(fc)), fc_max_t=np.nan, fc_min_t=np.nan)
    return res


def concordancia(r_a, r_b, tol_s=0.05):
    """Concordancia entre dos listas de latidos: (coinciden, solo_a, solo_b) con tolerancia tol_s."""
    r_a, r_b = np.asarray(r_a, int), np.asarray(r_b, int)
    if len(r_a) == 0 or len(r_b) == 0:
        return 0, len(r_a), len(r_b)
    tol = int(round(tol_s * FS))
    j = np.searchsorted(r_b, r_a)
    d = np.full(len(r_a), np.iinfo(np.int64).max)
    for k in (j - 1, j):
        kk = np.clip(k, 0, len(r_b) - 1)
        d = np.minimum(d, np.abs(r_b[kk] - r_a))
    tp = int(np.sum(d <= tol))
    return tp, len(r_a) - tp, len(r_b) - tp
