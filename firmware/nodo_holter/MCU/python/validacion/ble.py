"""ble.py - Entrega de paquetes (PDR) y latencia MCU -> Nodo -> navegador (PROTOCOLO_VALIDACION.md §5 y §7.3).

Entradas
  - log serial del Nodo (python/log_serial.py): lineas "R,<t_us>,<seq>" = llegada de Fast_Telemetry al callback BLE,
    con el reloj del Nodo (esp_timer, us) y el contador del Holter (u16).
  - CSV del navegador (data/test_mode.js): "ping" (id, t_send_ms, t_recv_ms, t_nodo_us) y "rx" (t_recv_ms, seq).
  - el .BIN de la misma sesion: cortes de continuidad del ECG (N_breaks), que suben el contador sin paquete.

Entrega: N_gen = (seq_fin - seq_ini + 1) - N_breaks;  PDR_tramo = recibidos unicos / N_gen, IC 95 % Clopper-Pearson.

Latencia
  t0(k) = momento en que el MCU deja listo el paquete k. El MCU los arma con el reloj del SAADC (cristal), asi que
  t0(k) = alpha + beta*k en el reloj del Nodo. alpha y beta salen de la ENVOLVENTE INFERIOR (Moon, Skelly y Towsley,
  INFOCOM 1999): minimizar sum(a_k - alpha - beta*k) con a_k - alpha - beta*k >= 0 (programa lineal), por bloques de
  10 min. L1(k) = a_k - t0(k) es la latencia MCU->Nodo con un sesgo <= L_min (la del paquete mas rapido, que por el
  desfase entre el periodo de 200 ms y el intervalo de conexion es de pocos ms: se declara).
  Navegador: theta(t) = t_nodo - (t_send + t_recv)/2 con los pings de RTT minimo de cada 10 s, recta en t (deriva).
  L2 = t_recv_nav + theta - a_k ;  L_e2e = L1 + L2.
"""
import csv
import re

import numpy as np
from scipy import optimize, stats

PKT_S = 0.2                 # 50 muestras a 250 Hz
ENVELOPE_BLOCK = 3000       # paquetes por bloque de la envolvente (10 min)
PING_BLOCK_MS = 10000.0

_R = re.compile(r"(?:^|\t)R,(-?\d+),(\d+)\s*$")
_LOST = re.compile(r"(?:^|\t)#TEST,lost,(\d+)\s*$")


def unwrap16(seq):
    seq = np.asarray(seq, np.int64)
    if len(seq) == 0:
        return seq
    d = np.diff(seq)
    d = (d + 32768) % 65536 - 32768
    return np.r_[seq[0], seq[0] + np.cumsum(d)]


def read_nodo_log(path, with_lost=False):
    """(t_us, seq16) de cada linea R del log del Nodo, en orden. Con with_lost, ademas la suma de "#TEST,lost,<n>":
    llegadas que el Nodo recibio pero no alcanzo a escribir por serial (su cola de 64 se lleno)."""
    t, s, lost = [], [], 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            m = _R.search(line)
            if m:
                t.append(int(m.group(1)))
                s.append(int(m.group(2)))
                continue
            m = _LOST.search(line)
            if m:
                lost += int(m.group(1))
    out = (np.array(t, np.int64), np.array(s, np.int64))
    return out + (lost,) if with_lost else out


def read_nav_csv(path):
    pings, rx = [], []
    with open(path, encoding="utf-8") as f:
        rows = [r for r in csv.reader(line for line in f if not line.startswith("#"))]
    for r in rows[1:]:
        if not r:
            continue
        if r[0] == "ping":
            pings.append((int(r[1]), float(r[2]), float(r[3]), int(r[4])))
        elif r[0] == "rx":
            rx.append((float(r[3]), int(r[5])))
    return np.array(pings, float).reshape(-1, 4), np.array(rx, float).reshape(-1, 2)


def clopper_pearson(k, n, conf=0.95):
    if n == 0:
        return np.nan, np.nan
    a = 1 - conf
    lo = stats.beta.ppf(a / 2, k, n - k + 1) if k > 0 else 0.0
    hi = stats.beta.ppf(1 - a / 2, k + 1, n - k) if k < n else 1.0
    return float(lo), float(hi)


def lower_envelope(k, a_ms):
    """alpha, beta (ms, ms/paquete) de la recta bajo todos los puntos que minimiza la suma de las distancias."""
    k = np.asarray(k, float)
    a = np.asarray(a_ms, float)
    kc, ac = k.mean(), a.min()
    x, y = k - kc, a - ac
    n = len(x)
    # max  n*alpha + beta*sum(x)   s.a.  alpha + beta*x_i <= y_i
    res = optimize.linprog(c=[-n, -x.sum()], A_ub=np.c_[np.ones(n), x], b_ub=y,
                           bounds=[(None, None), (None, None)], method="highs")
    if not res.success:
        raise RuntimeError("envolvente inferior: " + res.message)
    alpha_c, beta = res.x
    return alpha_c + ac - beta * kc, beta


def first_arrivals(t, seq):
    """Primera llegada de cada seq (desenvuelto) y la cantidad de duplicados descartados."""
    u, i = np.unique(seq, return_index=True)
    return u, t[i], len(seq) - len(u)


def clock_offset(pings):
    """theta(t_nav) en ms: recta por las muestras de RTT minimo de cada bloque de 10 s. Devuelve (c0, c1, incert_ms)."""
    if len(pings) == 0:
        return None
    ts, tr, tn = pings[:, 1], pings[:, 2], pings[:, 3] / 1000.0
    rtt = tr - ts
    mid = 0.5 * (ts + tr)
    theta = tn - mid
    blk = np.floor((mid - mid.min()) / PING_BLOCK_MS)
    sel = [np.flatnonzero(blk == b)[np.argmin(rtt[blk == b])] for b in np.unique(blk)]
    sel = np.array(sel, int)
    if len(sel) >= 2:
        c1, c0 = np.polyfit(mid[sel], theta[sel], 1)
    else:
        c1, c0 = 0.0, float(theta[sel][0])
    return float(c0), float(c1), float(np.median(rtt[sel]) / 2.0)


def analyze(nodo_log, nav_csv=None, n_breaks=0):
    t_us, s16, serial_lost = read_nodo_log(nodo_log, with_lost=True)
    if len(t_us) == 0:
        raise ValueError("%s: no hay lineas R (¿se abrio el dashboard con ?test=1?)" % nodo_log)
    seq = unwrap16(s16)
    useq, a_us, dup = first_arrivals(t_us, seq)
    s_first, s_last = int(useq.min()), int(useq.max())
    n_gen = (s_last - s_first + 1) - int(n_breaks)
    got1 = len(useq)

    # envolvente inferior por bloques
    a_ms = a_us / 1000.0
    t0 = np.full(len(useq), np.nan)
    for b0 in range(0, len(useq), ENVELOPE_BLOCK):
        sl = slice(b0, min(len(useq), b0 + ENVELOPE_BLOCK))
        if sl.stop - sl.start < 10:
            sl = slice(max(0, sl.stop - ENVELOPE_BLOCK), sl.stop)
        alpha, beta = lower_envelope(useq[sl], a_ms[sl])
        t0[b0:sl.stop] = alpha + beta * useq[b0:sl.stop]
    L1 = a_ms - t0

    res = dict(s_first=s_first, s_last=s_last, n_gen=n_gen, n_breaks=int(n_breaks), dup_nodo=dup, serial_lost=serial_lost,
               got_nodo=got1, pdr_nodo=got1 / n_gen if n_gen else np.nan, ci_nodo=clopper_pearson(got1, n_gen),
               l1_median=float(np.median(L1)), l1_p99=float(np.percentile(L1, 99)), l1_max=float(L1.max()))
    per = dict(seq=useq, t_rel_s=(useq - s_first) * PKT_S, L1=L1, L2=np.full(len(useq), np.nan),
               Le2e=np.full(len(useq), np.nan))
    lost_e2e = None
    if nav_csv is not None:
        pings, rx = read_nav_csv(nav_csv)
        off = clock_offset(pings)
        if len(rx):
            rs = unwrap16(rx[:, 1].astype(np.int64))
            rs = _align(rs, s_first)   # misma vuelta del contador de 16 bits que en el Nodo
            u2, i2 = np.unique(rs, return_index=True)
            tnav = rx[i2, 0]
            inwin = (u2 >= s_first) & (u2 <= s_last)
            u2, tnav = u2[inwin], tnav[inwin]
            res.update(got_nav=len(u2), pdr_e2e=len(u2) / n_gen if n_gen else np.nan,
                       ci_e2e=clopper_pearson(len(u2), n_gen),
                       pdr_nodo_nav=len(np.intersect1d(u2, useq)) / got1 if got1 else np.nan)
            lost_e2e = np.setdiff1d(np.arange(s_first, s_last + 1), u2)
            if off is not None:
                c0, c1, unc = off
                t2_nodo = tnav + c0 + c1 * tnav            # ms en el reloj del Nodo
                pos = np.searchsorted(useq, u2)
                ok = (pos < len(useq)) & (useq[np.minimum(pos, len(useq) - 1)] == u2)
                L2 = np.full(len(u2), np.nan)
                L2[ok] = t2_nodo[ok] - a_ms[pos[ok]]
                per["L2"][pos[ok]] = L2[ok]
                per["Le2e"][pos[ok]] = L2[ok] + L1[pos[ok]]
                le = per["Le2e"][np.isfinite(per["Le2e"])]
                l2 = per["L2"][np.isfinite(per["L2"])]
                res.update(sync_unc_ms=unc, clock_skew_ppm=c1 * 1e6,
                           l2_median=float(np.median(l2)) if len(l2) else np.nan,
                           l2_p99=float(np.percentile(l2, 99)) if len(l2) else np.nan,
                           l2_max=float(l2.max()) if len(l2) else np.nan,
                           le_median=float(np.median(le)) if len(le) else np.nan,
                           le_p99=float(np.percentile(le, 99)) if len(le) else np.nan,
                           le_max=float(le.max()) if len(le) else np.nan)
    per["lost_nodo"] = np.setdiff1d(np.arange(s_first, s_last + 1), useq)
    per["lost_e2e"] = lost_e2e
    per["s_first"] = s_first
    return res, per


def _align(rs, s_first):
    """Lleva el seq desenvuelto del navegador a la misma vuelta (multiplo de 65536) que el del Nodo."""
    base16 = s_first & 0xFFFF
    first16 = int(rs[0]) & 0xFFFF
    d = (first16 - base16 + 32768) % 65536 - 32768        # distancia corta entre el primero de cada uno
    return rs - int(rs[0]) + (s_first + d)


def per_minute(per, minutes=None):
    """Por minuto de sesion: perdidos (e2e si hay navegador, si no MCU->Nodo), mediana L1, mediana L2, P99 e2e."""
    if minutes is None:
        import sesion
        minutes = int(np.ceil(sesion.SESSION_S / 60.0))
    edges = np.arange(minutes + 1) * 60.0
    lost = per["lost_e2e"] if per["lost_e2e"] is not None else per["lost_nodo"]
    lost_t = (lost - per["s_first"]) * PKT_S
    out = []
    for m in range(minutes):
        sel = (per["t_rel_s"] >= edges[m]) & (per["t_rel_s"] < edges[m + 1])
        l1, l2, le = per["L1"][sel], per["L2"][sel], per["Le2e"][sel]
        f = lambda v, q=None: (float(np.nanmedian(v)) if q is None else float(np.nanpercentile(v, q))) \
            if np.isfinite(v).any() else np.nan
        out.append(dict(minute=m, lost=int(np.sum((lost_t >= edges[m]) & (lost_t < edges[m + 1]))),
                        l1_med=f(l1), l2_med=f(l2), le_p99=f(le, 99)))
    return out
