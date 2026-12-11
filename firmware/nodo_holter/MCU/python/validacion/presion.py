"""presion.py - Presion: seguimiento de la rampa de desinflado y ruido de piso (PROTOCOLO_VALIDACION.md §2 y §6).

Por ciclo, desde el DC crudo de 50 Hz del .BIN:
  mmHg = (codigo - zero_code_del_ciclo) * mmHg/codigo     (zero_code = media de la ventana de auto-cero del MISMO
                                                            ciclo, que el firmware graba cruda; pendiente del
                                                            encabezado v3)
  P_LP = pasabajos 0,5 Hz, Butterworth 4o orden, fase cero (quita el pulso >= 0,67 Hz y el rizado de 10 Hz)
  Ventana W: desde que P_LP baja 10 mmHg bajo su maximo hasta lo primero entre P_LP = 50 mmHg y 1 s antes de que la
  pendiente supere 10 mmHg/s (apertura total por termino temprano o vaciado).
  P-A  e_r = r - 3,0 mmHg/s, con r = -pendiente de la recta de minimos cuadrados sobre W  (exactitud del lazo)
       sigma_r = desviacion estandar de la tasa local (regresion de 2 s cada 200 ms, la misma del lazo) en W
  P-B  sigma_DC = desviacion estandar del DC (mmHg) en la ventana de auto-cero (1 s, manga a la atmosfera)
La referencia es la ESPECIFICACION (3,0 mmHg/s), no la variable interna del controlador (p_ref se reajusta con el
anti-windup y no se graba).
"""
import numpy as np
from scipy import signal

import sesion
from holter_bin import (EVT_CYCLE_END, EVT_CYCLE_START, FS, OUT_ABORTED, OUT_SKIPPED, PRS_DECIM)

PRS_FS = FS // PRS_DECIM            # 50 Hz
TARGET = 3.0                        # NIBP_DEFLATE_RATE_TARGET
LP_HZ = 0.5
W_DROP_MMHG = 10.0
W_END_MMHG = 50.0
OPEN_RATE = 10.0                    # mmHg/s: valvula abierta del todo (fin del desinflado controlado)
LOCAL_WIN_S = 2.0
LOCAL_STEP_S = 0.2
ZERO_N = 50
CYCLE_GAP_S = 5.0                   # mas de esto sin muestras = otro ciclo
_LP = signal.butter(4, LP_HZ, btype="low", fs=PRS_FS, output="sos")


def split_cycles(sess):
    """Corta las muestras de presion en ciclos (saltos de indice de mas de CYCLE_GAP_S)."""
    idx = sess.prs_idx
    if len(idx) == 0:
        return []
    cut = np.flatnonzero(np.diff(idx) > CYCLE_GAP_S * FS) + 1
    bounds = np.r_[0, cut, len(idx)]
    return [(int(a), int(b)) for a, b in zip(bounds[:-1], bounds[1:])]


def _uniform(t, y):
    """Remuestrea a 50 Hz exactos (huecos internos cortos interpolados). Devuelve t_u, y_u y cuantos huecos hubo."""
    t_u = np.arange(t[0], t[-1] + 1e-9, 1.0 / PRS_FS)
    gaps = int(np.sum(np.diff(t) > 1.5 / PRS_FS))
    return t_u, np.interp(t_u, t, y), gaps


def local_rates(t, p, win_s=LOCAL_WIN_S, step_s=LOCAL_STEP_S):
    """Tasa de desinflado (mmHg/s, positiva bajando) por regresion de win_s cada step_s."""
    n = int(round(win_s * PRS_FS))
    step = int(round(step_s * PRS_FS))
    out_t, out_r = [], []
    for k in range(0, len(p) - n + 1, step):
        tt, pp = t[k:k + n], p[k:k + n]
        out_t.append(tt[-1])
        out_r.append(-np.polyfit(tt - tt[0], pp, 1)[0])
    return np.array(out_t), np.array(out_r)


def deflation_window(t, p_lp):
    """(i0, i1) de la ventana W sobre la presion filtrada, o None."""
    i_max = int(np.argmax(p_lp))
    p_max = p_lp[i_max]
    after = np.flatnonzero(p_lp[i_max:] <= p_max - W_DROP_MMHG)
    if len(after) == 0:
        return None
    i0 = i_max + int(after[0])
    rate = -np.gradient(p_lp, t)
    ends = []
    e50 = np.flatnonzero(p_lp[i0:] <= W_END_MMHG)
    if len(e50):
        ends.append(i0 + int(e50[0]))
    eo = np.flatnonzero(rate[i0:] > OPEN_RATE)
    if len(eo):
        ends.append(max(i0, i0 + int(eo[0]) - PRS_FS))
    i1 = min(ends) if ends else len(p_lp) - 1
    if (t[i1] - t[i0]) < 5.0:
        return None
    return i0, i1


def analyze_cycle(sess, a, b):
    """Un ciclo (muestras [a, b) de presion). Devuelve un dict con las metricas y las series para el grafico."""
    idx = sess.prs_idx[a:b]
    dc = sess.prs_dc[a:b]
    ac = sess.prs_ac[a:b]
    t = idx / float(FS)
    k = sess.prs_mmhg_per_code
    # Las primeras ZERO_N muestras del ciclo son la ventana de auto-cero: el firmware graba solo las de la ventana (no
    # las del asentamiento) y antes que cualquier otra cosa del ciclo (run_autozero_phase, nibp_control.c).
    nz = min(ZERO_N, b - a)
    zero = float(np.mean(dc[:nz]))
    row = dict(t_start=float(t[0]), t_end=float(t[-1]), zero_code=zero,
               sigma_dc_mmhg=float(np.std(dc[:nz], ddof=1) * k), sigma_ac_codes=float(np.std(ac[:nz], ddof=1)),
               n_zero=int(nz), r_mean=np.nan, e_r=np.nan, sigma_r=np.nan, w_t0=np.nan, w_t1=np.nan, gaps=0,
               p_max=np.nan, motivo="")
    mmhg = (dc - zero) * k
    t_u, p_u, gaps = _uniform(t, mmhg)
    row["gaps"] = gaps
    p_lp = signal.sosfiltfilt(_LP, p_u) if len(p_u) > 30 else p_u
    row["p_max"] = float(np.max(p_lp))
    w = deflation_window(t_u, p_lp)
    series = dict(t=t_u - t_u[0], p_raw=p_u, p_lp=p_lp, w=None)
    if w is None:
        row["motivo"] = "sin desinflado medible"
        return row, series
    i0, i1 = w
    tw, pw = t_u[i0:i1 + 1], p_lp[i0:i1 + 1]
    slope = np.polyfit(tw - tw[0], pw, 1)[0]
    _, rates = local_rates(tw, pw)
    row.update(r_mean=float(-slope), e_r=float(-slope - TARGET), sigma_r=float(np.std(rates, ddof=1)) if len(rates) > 1 else np.nan,
               w_t0=float(tw[0] - t_u[0]), w_t1=float(tw[-1] - t_u[0]))
    series["w"] = (i0, i1)
    series["rates"] = local_rates(tw, pw)
    return row, series


def analyze(sess):
    """Lista de (fila, series) por ciclo, con nombre P1.. y condicion segun sesion.PRESSURE_SLOTS."""
    starts = sess.events_of(EVT_CYCLE_START)
    ends = sess.events_of(EVT_CYCLE_END)
    out = []
    for n, (a, b) in enumerate(split_cycles(sess)):
        row, series = analyze_cycle(sess, a, b)
        t0 = row["t_start"]
        # nombre y condicion: el slot del protocolo mas cercano al inicio del ciclo
        name, cond = "P%d" % (n + 1), sesion.block_at(t0).name if sesion.block_at(t0) else "?"
        best = min(sesion.PRESSURE_SLOTS, key=lambda s: abs(s[1] - t0))
        if abs(best[1] - t0) < 60:
            name, cond = best[0], best[2]
        # desenlace del ciclo (evento fin de ciclo mas cercano posterior al inicio)
        out_code = None
        st = min(starts, key=lambda e: abs(e[0] - t0), default=None)
        if st is not None:
            fin = [e for e in ends if e[0] >= st[0] - 1]
            if fin:
                out_code = min(fin, key=lambda e: e[0])[2]
        row.update(name=name, cond=cond, outcome=out_code)
        if out_code in (OUT_ABORTED, OUT_SKIPPED):
            row["motivo"] = "ciclo abortado" if out_code == OUT_ABORTED else "ciclo omitido"
            row["e_r"] = row["sigma_r"] = np.nan
        out.append((row, series))
    return out


def noise_floor(rows, conds=("Reposo",)):
    """sigma_DC combinado (raiz de la media de sigma^2) de los ciclos de las condiciones dadas (por defecto, P1)."""
    s = [r["sigma_dc_mmhg"] for r in rows if r["cond"] in conds and np.isfinite(r["sigma_dc_mmhg"])]
    return float(np.sqrt(np.mean(np.square(s)))) if s else np.nan
