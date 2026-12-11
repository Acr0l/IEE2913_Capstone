"""ecg_snr.py - Calidad del ECG: SNR en dB por plantilla y residuo (PROTOCOLO_VALIDACION.md §1).

Metodo (Iravanian & Tung, IEEE TBME 2002; validado por Aldecoa Sanchez del Rio et al., CinC 2011, r = 1,00 contra
el SNR verdadero, ventana optima de 30 s):
  1. codigo ADC crudo del .BIN -> mV en el pin del ADC (la ganancia del AD8232 se cancela en el cociente);
  2. pasabanda 0,5-40 Hz, Butterworth de 4o orden, fase cero (sin notch: es la banda que ve el cuidador);
  3. ondas R offline (Pan-Tompkins, este archivo) refinadas al maximo local en -200/+50 ms;
  4. por ventana de 30 s: segmentos [r - RR/3, r + 2RR/3) (RR = mediana de la ventana), plantilla = promedio,
     residuo = segmento - plantilla;
  5. Pn = M/(M-1) * media(residuo^2); Ps = media(plantilla^2) - Pn/M; SNR = 10 log10(Ps/Pn)
     (la correccion quita el sesgo por M finito: +0,15 dB con M = 30 sin ella).
Una ventana es NO computable si tiene un hueco, electrodo suelto, saturacion, la bandera de estabilizacion, o
menos del 50 % de los latidos esperados (segun la mediana de RR del bloque). Se informa el % de no computables.
Ninguna ventana se excluye por el protocolo (§6, version 6): las que se cruzan con un ciclo de presion entran igual y
llevan presion = True, para informar ademas el SNR con y sin presion.
"""
import numpy as np
from scipy import signal

import sesion
from holter_bin import FS

BAND = (0.5, 40.0)
SAT_LOW, SAT_HIGH = 682, 14336          # los del firmware (ecg_analysis.c / mcu_ecg_golden.json)
MIN_BEATS = 5
MIN_BEAT_FRACTION = 0.5
_BP = signal.butter(4, BAND, btype="bandpass", fs=FS, output="sos")
_PT = signal.butter(2, (5.0, 15.0), btype="bandpass", fs=FS, output="sos")
MIN_RUN_S = 3.0
MIN_WINDOW_S = 20.0                     # ventana recortada por la estabilizacion: minimo util
FLOOR_FRAC = 0.10


def bandpass(x, sos=_BP):
    """Filtro de fase cero por tramos contiguos sin NaN (un hueco no contamina lo que lo rodea)."""
    x = np.asarray(x, float)
    y = np.full_like(x, np.nan)
    ok = ~np.isnan(x)
    if not ok.any():
        return y
    edges = np.flatnonzero(np.diff(np.r_[0, ok.astype(np.int8), 0]))
    for a, b in zip(edges[0::2], edges[1::2]):
        if b - a >= MIN_RUN_S * FS:
            y[a:b] = signal.sosfiltfilt(sos, x[a:b])
    return y


def _mwi(xf, invalid):
    x = np.nan_to_num(xf, nan=0.0)
    b = signal.sosfiltfilt(_PT, x)
    d = np.convolve(b, np.array([1, 2, 0, -2, -1]) * (FS / 8.0), mode="same")
    w = int(0.150 * FS)
    mwi = np.convolve(d * d, np.ones(w) / w, mode="same")
    if invalid is not None:
        bad = np.convolve(np.asarray(invalid, float), np.ones(2 * w + 1), mode="same") > 0
        mwi[bad] = 0.0
    return x, mwi


def _detect_pass(mwi, pk, floor):
    """Umbrales adaptativos de Pan-Tompkins sobre los picos pk de la integral. floor = umbral minimo absoluto."""
    refr, relearn = int(0.25 * FS), 2 * FS

    def learn(i):
        seg = mwi[i:i + relearn]
        seg = seg[seg > 0] if np.any(seg > 0) else seg
        return 0.25 * float(np.max(seg)), 0.5 * float(np.mean(seg))

    spki, npki = learn(int(pk[0]))
    thr = max(floor, npki + 0.25 * (spki - npki))
    qrs, rr = [], []
    last_i = -10 ** 9
    last_learn = int(pk[0])
    for i in pk:
        i = int(i)
        if i - max(last_i, last_learn) > relearn:
            spki, npki = learn(i)
            thr = max(floor, npki + 0.25 * (spki - npki))
            last_learn = i
            rr = []
        if mwi[i] > thr and i - last_i >= refr:
            if qrs and i - qrs[-1] <= relearn:
                rr.append(i - qrs[-1])
                if rr[-1] > 1.66 * np.mean(rr[-8:]):
                    cand = [int(j) for j in pk if qrs[-1] + refr <= j <= i - refr and mwi[j] > max(floor, 0.5 * thr)]
                    if cand:
                        qrs.append(max(cand, key=lambda k: mwi[k]))
            qrs.append(i)
            last_i = i
            spki = 0.125 * mwi[i] + 0.875 * spki
        else:
            npki = 0.125 * mwi[i] + 0.875 * npki
        thr = max(floor, npki + 0.25 * (spki - npki))
    return np.array(sorted(set(qrs)), int)


def detect_r(xf, invalid=None):
    """Detector de Pan-Tompkins (1985) sobre la senal ya filtrada 0,5-40 Hz. Devuelve indices de las R.
    Banda 5-15 Hz -> derivada -> cuadrado -> integracion de 150 ms -> umbrales adaptativos (SPKI/NPKI) con
    refractario de 250 ms y busqueda hacia atras si un RR supera 1,66 veces el promedio.
    Robustez (offline):
      - `invalid` (bool por muestra: hueco, electrodo suelto, saturacion) se anula antes de buscar;
      - si pasan 2 s sin latido los umbrales se vuelven a aprender con los 2 s SIGUIENTES (un artefacto grande no deja
        el umbral trabado para siempre);
      - dos pasadas: la segunda no baja de FLOOR_FRAC x (mediana de la energia de los QRS de la primera), asi un tramo
        plano o de ruido puro no se llena de latidos falsos al reaprender."""
    if len(xf) < FS:
        return np.zeros(0, int)
    x, mwi = _mwi(xf, invalid)
    pk, _ = signal.find_peaks(mwi, distance=int(0.25 * FS))
    if len(pk) == 0:
        return np.zeros(0, int)
    q1 = _detect_pass(mwi, pk, 0.0)
    floor = FLOOR_FRAC * float(np.median(mwi[q1])) if len(q1) >= 5 else 0.0
    qrs = _detect_pass(mwi, pk, floor)
    if len(qrs) == 0:
        return qrs
    # pico de la R en la senal 0,5-40 Hz: polaridad dominante del registro
    lo, hi = int(0.200 * FS), int(0.050 * FS)

    def win(q):
        return x[max(0, q - lo):q + hi + 1]
    pol = np.sign(np.median([win(q)[np.argmax(np.abs(win(q)))] for q in qrs])) or 1.0
    r = np.unique(np.array([max(0, q - lo) + int(np.argmax(pol * win(q))) for q in qrs], int))
    # dos detecciones a menos de 200 ms: se queda la de mayor amplitud
    keep = [int(r[0])]
    for v in r[1:]:
        v = int(v)
        if v - keep[-1] < int(0.2 * FS):
            if pol * x[v] > pol * x[keep[-1]]:
                keep[-1] = v
        else:
            keep.append(v)
    return np.array(keep, int)


def invalid_mask(sess):
    """Muestras donde no se busca latido: sin dato, electrodo suelto o ADC saturado."""
    raw = sess.ecg_code
    return np.isnan(raw) | sess.ecg_leadoff | (raw <= SAT_LOW) | (raw >= SAT_HIGH)


def snr_of_segments(X):
    """SNR (dB) de una matriz M x L de latidos alineados, con la correccion por M finito. NaN si no se puede."""
    M = X.shape[0]
    if M < 2:
        return np.nan, np.nan, np.nan
    t = X.mean(axis=0)
    pn = (M / (M - 1.0)) * np.mean((X - t) ** 2)
    ps = np.mean(t ** 2) - pn / M
    if pn <= 0 or ps <= 0:
        return np.nan, ps, pn
    return 10.0 * np.log10(ps / pn), ps, pn


def window_snr(xf, r, s0, s1, rr_block):
    """SNR de la ventana [s0, s1) (muestras). Devuelve (snr_db, M, rr_s, motivo); motivo '' si es computable."""
    rw = r[(r >= s0) & (r < s1)]
    if len(rw) < 3:
        return np.nan, len(rw), np.nan, "pocos latidos (%d)" % len(rw)
    rr = float(np.median(np.diff(rw)))
    pre, post = int(round(rr / 3.0)), int(round(2.0 * rr / 3.0))
    segs = [xf[i - pre:i + post] for i in rw if i - pre >= s0 and i + post <= s1]
    M = len(segs)
    expected = (s1 - s0) / rr_block if rr_block and rr_block > 0 else M
    if M < MIN_BEATS or M < MIN_BEAT_FRACTION * expected:
        return np.nan, M, rr / FS, "pocos latidos (%d de ~%.0f)" % (M, expected)
    X = np.vstack(segs)
    if np.isnan(X).any():
        return np.nan, M, rr / FS, "sin dato"
    snr, _ps, _pn = snr_of_segments(X)
    if np.isnan(snr):
        return np.nan, M, rr / FS, "potencia de senal no positiva"
    return snr, M, rr / FS, ""


def analyze(sess, windows=None):
    """Lista de dicts por ventana: cond, t0, t1, presion, M, rr_s, snr_db, computable, motivo."""
    mv = sess.ecg_code * sess.mv_per_code
    xf = bandpass(mv)
    r = detect_r(xf, invalid_mask(sess))
    if windows is None:
        windows = sesion.ecg_windows(sess)
    # mediana de RR por condicion (latidos esperados)
    rr_cond = {}
    for b in sesion.BLOCKS:
        s0, s1 = sesion.sample_range(b.t0, b.t1)
        rb = r[(r >= s0) & (r < s1)]
        if len(rb) >= 3:
            rr_cond.setdefault(b.name, []).extend(np.diff(rb).tolist())
    rr_med = {k: float(np.median(v)) for k, v in rr_cond.items()}
    out = []
    n = len(sess.ecg_code)
    for cond, t0, t1, con_presion in windows:
        s0, s1 = sesion.sample_range(t0, t1)
        row = dict(cond=cond, t0=t0, t1=t1, presion=bool(con_presion), M=0, rr_s=np.nan, snr_db=np.nan,
                   computable=False, motivo="")
        # La estabilizacion del AD8232 (bandera de los primeros ~2 s) solo recorta el inicio de la primera ventana: se
        # usa el resto, si quedan al menos MIN_WINDOW_S (no se bota la ventana entera).
        st = np.flatnonzero(sess.ecg_settling[s0:s1]) if s1 <= n else np.zeros(0, int)
        if len(st) and st[-1] + 1 < s1 - s0 and not sess.ecg_settling[s0 + st[-1] + 1:s1].any():
            if (s1 - (s0 + st[-1] + 1)) >= MIN_WINDOW_S * FS:
                s0 = s0 + st[-1] + 1
        if s1 > n:
            row["motivo"] = "fuera del registro"
        else:
            raw = sess.ecg_code[s0:s1]
            if np.isnan(raw).any():
                row["motivo"] = "sin dato (hueco)"
            elif sess.ecg_leadoff[s0:s1].any():
                row["motivo"] = "electrodo suelto"
            elif ((raw <= SAT_LOW) | (raw >= SAT_HIGH)).any():
                row["motivo"] = "saturacion"
            elif sess.ecg_settling[s0:s1].any():
                row["motivo"] = "estabilizando"
            else:
                snr, M, rr_s, motivo = window_snr(xf, r, s0, s1, rr_med.get(cond))
                row.update(M=M, rr_s=rr_s, snr_db=snr, computable=(motivo == ""), motivo=motivo)
        out.append(row)
    return out, r


def _stats(cand):
    ok = np.array([w["snr_db"] for w in cand if w["computable"]])
    return dict(
        n=len(ok), n_cand=len(cand),
        no_comp_pct=(100.0 * (len(cand) - len(ok)) / len(cand)) if cand else np.nan,
        median=float(np.median(ok)) if len(ok) else np.nan,
        p25=float(np.percentile(ok, 25)) if len(ok) else np.nan,
        p75=float(np.percentile(ok, 75)) if len(ok) else np.nan,
        min=float(ok.min()) if len(ok) else np.nan,
        max=float(ok.max()) if len(ok) else np.nan,
    )


def summarize(rows):
    """Por condicion, sobre TODAS sus ventanas: n usadas, mediana, P25, P75, min, max, % no computables. Ademas,
    'sin_presion' y 'con_presion': las mismas cifras separando las ventanas por la etiqueta (ninguna se descarta)."""
    res = {}
    for cond in sesion.ECG_CONDITIONS:
        cand = [w for w in rows if w["cond"] == cond]
        res[cond] = _stats(cand)
        res[cond]["sin_presion"] = _stats([w for w in cand if not w["presion"]])
        res[cond]["con_presion"] = _stats([w for w in cand if w["presion"]])
    return res
