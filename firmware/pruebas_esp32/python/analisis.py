"""Análisis de la calibración del PID y de las pruebas (sin GUI, para poder probarlo solo).

  identificar()      ajusta un modelo FOPDT a los escalones de apertura de la válvula
  gains_simc()       constantes PI(D) a partir del modelo
  analizar_prueba()  métricas de un ciclo completo (inflado, espera, desinflado, PID, energía)
  exportar_prueba()  carpeta con figura.png, pid.png, resumen.csv/json, datos.csv y reporte.pdf
"""
import csv
import json
import os

import numpy as np
from matplotlib.backends.backend_agg import FigureCanvasAgg
from matplotlib.backends.backend_pdf import PdfPages
from matplotlib.figure import Figure
from matplotlib.patches import Patch
from scipy.optimize import least_squares
from scipy.signal import lfilter

FS = 200
NAN = float("nan")
_trapz = getattr(np, "trapezoid", None) or np.trapz   # numpy 2 renombró trapz

C_DC, C_AC, C_PW, C_EN = "#1f4e9c", "#c0501a", "#2e7d32", "#455a64"
PH_COL = {1: "#90caf9", 2: "#ce93d8", 3: "#80cbc4"}
PH_NAME = {1: "Inflado", 2: "Espera", 3: "Desinflado"}


# ------------------------------------------------------------------ utilidades
def slope_trailing(x, n, fs=FS):
    """Pendiente [unidad/s] de la recta de mínimos cuadrados sobre las últimas n muestras (NaN al inicio)."""
    x = np.asarray(x, float)
    out = np.full(len(x), np.nan)
    if n < 2 or len(x) < n:
        return out
    k = np.arange(n) - (n - 1) / 2.0
    out[n - 1:] = np.convolve(x, k[::-1], mode="valid") * fs / np.sum(k * k)
    return out


def hold_at(tx, vx, t):
    """Valor de una señal escalonada (muestreo y retención) vx(tx) evaluada en t."""
    tx, vx = np.asarray(tx, float), np.asarray(vx, float)
    if len(tx) == 0:
        return np.zeros(len(t))
    i = np.clip(np.searchsorted(tx, t, side="right") - 1, 0, len(tx) - 1)
    return vx[i]


def fmt(v, nd=1, unit=""):
    if v is None or (isinstance(v, float) and not np.isfinite(v)):
        return "n/d"
    v = round(v, nd) + 0.0                       # evita "-0"
    return ("%.*f" % (nd, v)) + (" " + unit if unit else "")


def first_run(mask):
    """(i0, i1) del primer tramo contiguo True, o None."""
    idx = np.flatnonzero(mask)
    if not len(idx):
        return None
    brk = np.flatnonzero(np.diff(idx) > 1)
    return int(idx[0]), int(idx[brk[0]] if len(brk) else idx[-1])


# ------------------------------------------------------------------ identificación
def _simular(tg, tx, ox, t_sim0, K, tau, theta, dt=0.05):
    """y(t): apertura retardada theta y filtrada por un polo tau. Devuelve y en tg."""
    ts = np.arange(t_sim0, tg[-1] + dt, dt)
    ud = hold_at(tx, ox, ts - theta)
    a = np.exp(-dt / max(tau, 1e-3))
    y = lfilter([1 - a], [1, -a], ud, zi=[a * ud[0]])[0]
    return np.interp(tg, ts, y)


def identificar(t, p, tx, ox, win_s, t_fit0, extra_pre=4.0):
    """Ajusta  z(t) = (P/Pref)^a * (z0 + K * y(t)),  y = lag_tau(apertura(t - theta)),  z = -pendiente.

    t, p   : tiempo [s] y presión [mmHg] a 200 Hz (debe incluir >= win_s + extra_pre antes de t_fit0)
    tx, ox : registro de la apertura comandada (tiempo del ESP, %), escalonado
    Devuelve dict con K [(mmHg/s)/%], tau, theta [s], z0, a, Pref, r2, desvíos y las curvas del ajuste."""
    t, p = np.asarray(t, float), np.asarray(p, float)
    n = max(3, int(round(win_s * FS)))
    z = -slope_trailing(p, n)
    pm = np.convolve(p, np.ones(n) / n, mode="full")[:len(p)]          # presión media de la misma ventana
    idx = np.arange(n - 1, len(t), 10)                                  # rejilla de 20 Hz
    tg, zg, pg = t[idx], z[idx], pm[idx]
    use = tg >= t_fit0
    if use.sum() < 40:
        raise ValueError("muy pocos datos para identificar")
    pref = float(np.mean(pg[use][:20]))
    t_sim0 = t_fit0 - extra_pre
    u_fit = hold_at(tx, ox, tg[use])
    dU = float(np.ptp(u_fit))
    if dU < 1.0:
        raise ValueError("la apertura casi no cambió durante el ajuste")
    hi, lo = u_fit >= np.median(u_fit), u_fit < np.median(u_fit)
    K0 = max((np.mean(zg[use][hi]) - np.mean(zg[use][lo])) / dU, 1e-3)

    def model(x):
        K, tau, th, z0, a = x
        y = _simular(tg[use], tx, ox, t_sim0, K, tau, th)
        return (np.clip(pg[use], 5, None) / pref) ** a * (z0 + K * y)

    def res(x):
        return model(x) - zg[use]

    x0 = [K0, 1.0, win_s / 2.0, float(np.mean(zg[use][lo]) - K0 * np.mean(u_fit[lo])), 0.7]
    lb = [1e-4, 0.05, 0.0, -10.0, 0.0]
    ub = [10.0, 15.0, 6.0, 10.0, 1.5]
    sol = least_squares(res, x0, bounds=(lb, ub), x_scale=[0.05, 1.0, 0.5, 1.0, 0.5], max_nfev=200)
    r = sol.fun
    sst = float(np.sum((zg[use] - zg[use].mean()) ** 2))
    r2 = 1 - float(np.sum(r ** 2)) / sst if sst > 0 else NAN
    dof = max(len(r) - 5, 1)
    try:
        cov = np.linalg.pinv(sol.jac.T @ sol.jac) * float(np.sum(r ** 2)) / dof
        sd = np.sqrt(np.clip(np.diag(cov), 0, None))
    except np.linalg.LinAlgError:
        sd = np.full(5, NAN)
    if not np.all(np.isfinite(sd)):
        sd = np.full(5, NAN)
    K, tau, th, z0, a = sol.x
    return dict(K=K, tau=tau, theta=th, z0=z0, a=a, Pref=pref, r2=r2, rmse=float(np.sqrt(np.mean(r ** 2))),
                sd_K=sd[0], sd_tau=sd[1], sd_theta=sd[2], dU=dU, at_bounds=[
                    nm for nm, v, l, u in zip(("K", "tau", "theta", "z0", "a"), sol.x, lb, ub)
                    if v <= l * 1.001 + 1e-9 or v >= u * 0.999],
                tg=tg[use], zg=zg[use], zfit=model(sol.x), ug=u_fit, win_s=win_s, n=int(use.sum()))


TAU_MIN = 0.3         # [s] piso de τ para calcular Kp (la ventana de pendiente ya suaviza al menos eso)
HOLD_BAND_S = 5.0     # el asentamiento exige estar dentro de la banda al menos este tiempo seguido
TAUC = {"Suave": 3.0, "Normal": 2.0, "Rápido": 1.0}


def gains_simc(K, tau, theta, kind="Normal"):
    """PI por SIMC sobre FOPDT. e = z_ref - z  [mmHg/s],  u = kp*e + ki*∫e  [% de apertura]."""
    th = max(theta, 0.25)
    tau = max(tau, TAU_MIN)                 # τ y θ se reparten mal en plantas dominadas por retardo: piso de diseño
    tc = TAUC[kind] * th
    kc = tau / (K * (tc + th))
    ti = min(tau, 4 * (tc + th))
    kp = float(np.clip(kc, 0.05, 50.0))
    ki = float(np.clip(kc / ti, 0.05, 100.0))
    return dict(kp=kp, ki=ki, kd=0.0, tauc=tc, ti=ti, settle_est=4 * tc + th)


def diagnostico_ident(r, o_star, rate_reached):
    w = []
    if not rate_reached:
        w.append("No se alcanzó la pendiente objetivo con la apertura máxima: la válvula/bomba no da para ese ritmo.")
    if not np.isfinite(r["r2"]) or r["r2"] < 0.75:
        w.append("Ajuste pobre (R² = %s): el ruido o el rizado del PWM dominan; repite o amplía la ventana de pendiente." %
                 fmt(r["r2"], 2))
    if r["K"] * r["dU"] < 0.3:
        w.append("El escalón produjo menos de 0.3 mmHg/s: sube Δ o revisa la zona muerta de la válvula.")
    if r["at_bounds"]:
        w.append("Parámetros en el límite del ajuste: " + ", ".join(r["at_bounds"]) + ".")
    if np.isfinite(r["sd_K"]) and r["sd_K"] > 0.25 * r["K"]:
        w.append("K con incertidumbre > 25 %: poco fiable.")
    if r["a"] > 1.1 or r["a"] < 0.2:
        w.append("Exponente de presión inusual (a = %.2f): la ganancia depende demasiado de la presión." % r["a"])
    return w


# ------------------------------------------------------------------ análisis de prueba
def _energia(tt, pw):
    if len(tt) < 2 or not np.all(np.isfinite(pw)):
        return NAN
    return float(_trapz(pw, tt))


def analizar_prueba(d, p):
    """d: dict de arrays (t, esp, mm, dc, ac, fase, bomba, valv, sh, vb, xt, xo, ina_ok)
       p: dict de parámetros (target, slope_tgt, band, rshunt, win, endp, ...). Devuelve (d2, m)."""
    d = {k: (np.asarray(v, float) if k not in ("ina_ok",) else v) for k, v in d.items()}
    fase = d["fase"]
    r1 = first_run(fase == 1)
    if r1 is None:
        raise ValueError("no hay fase de inflado en los datos")
    t0 = d["t"][r1[0]]
    t = d["t"] - t0
    d2 = dict(d)
    d2["t"] = t
    d2["xt"] = np.asarray(d["xt"], float) - t0
    mm = d["mm"]
    m = {"t0_esp_ms": float(d["esp"][r1[0]])}

    n = max(3, int(round(p["win"] * FS)))
    sl = slope_trailing(mm, n)
    d2["sl"] = sl
    d2["ap"] = hold_at(d2["xt"], d["xo"], t) if len(d["xo"]) else np.full(len(t), NAN)

    # --- fases
    R = {c: first_run(fase == c) for c in (1, 2, 3)}
    rend = first_run(((fase == 4) | (fase == 5)) & (np.arange(len(t)) > R[1][1]))   # fin DESPUÉS del inflado
    m["abortado"] = bool(rend is not None and fase[rend[0]] == 5)
    i_end = rend[0] if rend else len(t) - 1
    m["t_ciclo"] = float(t[i_end])
    pre = mm[:R[1][0] + 1][-40:]
    p0 = float(np.mean(pre)) if len(pre) else NAN
    m["p_inicial"] = p0

    # inflado
    i0, i1 = R[1]
    m["t_inflado"] = float(t[i1] - t[i0])
    p_end = float(np.mean(mm[max(i1 - 20, i0):i1 + 1]))
    m["p_fin_inflado"] = p_end
    m["dp_inflado"] = p_end - p0
    m["tasa_inflado"] = m["dp_inflado"] / m["t_inflado"] if m["t_inflado"] > 0 else NAN
    sl_inf = slope_trailing(mm[i0:i1 + 1], max(3, int(0.5 * FS)))
    m["tasa_inflado_pico"] = float(np.nanmax(sl_inf)) if np.isfinite(sl_inf).any() else NAN
    j = R[2][1] if R[2] else i1
    m["sobreimpulso_inflado"] = float(np.max(mm[i0:j + 1]) - p["target"])

    # espera
    if R[2]:
        h0, h1 = R[2]
        m["t_espera"] = float(t[h1] - t[h0])
        if m["t_espera"] > 0.6:
            k = int(0.2 * FS)
            drop = float(np.mean(mm[h0:h0 + k]) - np.mean(mm[h1 - k:h1 + 1]))
            m["fuga_espera"] = drop / (m["t_espera"] - 0.2)
        else:
            m["fuga_espera"] = NAN
    else:
        m["t_espera"], m["fuga_espera"] = 0.0, NAN

    # desinflado
    if R[3]:
        e0, e1 = R[3]
        m["t_desinflado"] = float(t[e1] - t[e0])
        m["p_ini_desinflado"] = float(np.mean(mm[e0:e0 + 20]))
        m["p_fin_desinflado"] = float(np.mean(mm[max(e1 - 5, e0):e1 + 1]))
        m["dp_desinflado"] = m["p_ini_desinflado"] - m["p_fin_desinflado"]
        m["tasa_desinflado"] = m["dp_desinflado"] / m["t_desinflado"] if m["t_desinflado"] > 0 else NAN
        ideal = (m["p_ini_desinflado"] - p["endp"]) / abs(p["slope_tgt"]) if p.get("mode", 1) == 1 else NAN
        m["t_desinflado_ideal"] = ideal
        m["slope_tgt"] = p["slope_tgt"]
    else:
        e0 = e1 = None
        for k in ("t_desinflado", "dp_desinflado", "tasa_desinflado", "p_ini_desinflado", "p_fin_desinflado",
                  "t_desinflado_ideal"):
            m[k] = NAN
    after = np.flatnonzero((np.arange(len(t)) >= i_end) & (mm < 5.0))
    m["t_hasta_atm"] = float(t[after[0]]) if len(after) else NAN

    # --- PID
    m.update(_pid_metricas(t, sl, d2["ap"], e0, e1, p))

    # --- potencia
    sh, vb = d["sh"], d["vb"]
    have = bool(d.get("ina_ok", 1)) and np.isfinite(sh).any() and np.isfinite(vb).any() and (np.nanmax(np.abs(sh)) > 0)
    m["ina_disponible"] = have
    amp = sh * 1e-6 / p["rshunt"]
    pw = vb * 1e-3 * amp
    d2["i_a"], d2["pw"] = amp, pw
    d2["e_j"] = np.concatenate([[0.0], np.cumsum(0.5 * (pw[1:] + pw[:-1]) * np.diff(t))]) if have else np.full(len(t), NAN)
    if have:
        d2["e_j"] = d2["e_j"] - d2["e_j"][R[1][0]]       # la energía cuenta desde el inicio del inflado
    if have:
        cyc = slice(R[1][0], i_end + 1)
        m["sat_ina"] = bool(np.nanmax(np.abs(sh)) >= 319000)
        m["i_reposo_ma"] = float(np.nanmedian(amp[:R[1][0]]) * 1e3) if R[1][0] > 20 else NAN
        m["i_medio_ma"] = float(np.nanmean(amp[cyc]) * 1e3)
        m["i_pico_ma"] = float(np.nanmax(amp[cyc]) * 1e3)
        m["i_rms_ma"] = float(np.sqrt(np.nanmean(amp[cyc] ** 2)) * 1e3)
        m["vbus_min"] = float(np.nanmin(vb[cyc]) * 1e-3)
        m["vbus_medio"] = float(np.nanmean(vb[cyc]) * 1e-3)
        m["p_medio_w"] = float(np.nanmean(pw[cyc]))
        m["p_pico_w"] = float(np.nanmax(pw[cyc]))
        m["e_total_j"] = _energia(t[cyc], pw[cyc])
        m["e_total_mwh"] = m["e_total_j"] / 3.6
        for c, nm in ((1, "inflado"), (2, "espera"), (3, "desinflado")):
            if R[c]:
                s = slice(R[c][0], R[c][1] + 1)
                m["e_%s_j" % nm] = _energia(t[s], pw[s])
            else:
                m["e_%s_j" % nm] = NAN
        m["e_por_mmhg_mj"] = m["e_inflado_j"] * 1e3 / m["dp_inflado"] if m["dp_inflado"] > 0 else NAN
    else:
        for k in ("sat_ina", "i_reposo_ma", "i_medio_ma", "i_pico_ma", "i_rms_ma", "vbus_min", "vbus_medio",
                  "p_medio_w", "p_pico_w", "e_total_j", "e_total_mwh", "e_inflado_j", "e_espera_j",
                  "e_desinflado_j", "e_por_mmhg_mj"):
            m[k] = NAN
    m["R"] = {str(k): (None if v is None else [float(t[v[0]]), float(t[v[1]])]) for k, v in R.items()}
    m["t_fin_ciclo"] = float(t[i_end])
    return d2, m


def _pid_metricas(t, sl, ap, e0, e1, p):
    keys = ("pid_asienta", "pid_t_asenta", "pid_t_subida", "pid_sobreimpulso", "pid_rms", "pid_iae",
            "pid_pct_banda", "pid_media", "pid_sigma", "pid_sesgo", "pid_ap_media", "pid_ap_sat")
    o = {k: NAN for k in keys}
    o["pid_asienta"] = False
    if e0 is None or p.get("mode", 1) != 1:
        return o
    tgt, band = p["slope_tgt"], p["band"]
    guard = 2.0                                    # el final (apertura total / venteo) no cuenta
    w = np.flatnonzero((np.arange(len(t)) >= e0) & (t <= t[e1] - guard))
    if len(w) < 40:
        return o
    z = sl[w]
    tw = t[w]
    err = z - tgt
    ok = np.isfinite(err)
    inband = ok & (np.abs(err) <= band)
    hold_n = max(10, min(int(HOLD_BAND_S * FS), len(w) // 2))
    run = np.convolve(inband.astype(int), np.ones(hold_n, int), "valid") == hold_n
    k_set = int(np.flatnonzero(run)[0]) if run.any() else None          # primera entrada que se sostiene
    t_start = t[e0]
    if k_set is not None:
        o["pid_asienta"] = True
        o["pid_t_asenta"] = float(tw[k_set] - t_start)
    # tiempo de subida 90 %
    up = np.flatnonzero(ok & (z <= 0.9 * tgt))
    o["pid_t_subida"] = float(tw[up[0]] - t_start) if len(up) else NAN
    # sobreimpulso (en magnitud de la tasa de caída)
    mag = np.nanmin(z)
    o["pid_sobreimpulso"] = float(max(0.0, (abs(mag) - abs(tgt)) / abs(tgt) * 100))
    o["pid_iae"] = float(np.nansum(np.abs(err[ok])) / FS)
    s = np.flatnonzero(ok) if k_set is None else np.flatnonzero(ok & (np.arange(len(w)) >= k_set))
    if k_set is None:                                  # sin asentar: mide desde 6 s para tener algo comparable
        s = np.flatnonzero(ok & (tw >= t_start + 6.0))
    if len(s) > 20:
        o["pid_rms"] = float(np.sqrt(np.mean(err[s] ** 2)))
        o["pid_pct_banda"] = float(100 * np.mean(np.abs(err[s]) <= band))
        o["pid_media"] = float(np.mean(z[s]))
        o["pid_sigma"] = float(np.std(z[s]))
        o["pid_sesgo"] = o["pid_media"] - tgt
    a = ap[w]
    if np.isfinite(a).any():
        o["pid_ap_media"] = float(np.nanmean(a))
        o["pid_ap_sat"] = float(100 * np.mean((a <= p.get("omin", 0) + 0.5) | (a >= p.get("omax", 100) - 0.5)))
    return o


# ------------------------------------------------------------------ tabla de métricas
def tabla(m, p):
    """Lista de (sección, [(etiqueta, valor_texto)])."""
    ina = m["ina_disponible"]
    nd = "n/d (sin INA219)"
    T = []
    T.append(("Ciclo completo", [
        ("Duración del ciclo", fmt(m["t_ciclo"], 1, "s") + (" (ABORTADO)" if m["abortado"] else "")),
        ("Hasta venteo (<5 mmHg)", fmt(m["t_hasta_atm"], 1, "s")),
        ("Mínimo teórico desinflado", fmt(m["t_desinflado_ideal"], 1, "s")),
    ]))
    T.append(("Inflado", [
        ("Tiempo", fmt(m["t_inflado"], 2, "s")),
        ("De → a", "%s → %s mmHg" % (fmt(m["p_inicial"], 0), fmt(m["p_fin_inflado"], 0))),
        ("Tasa media / pico", "%s / %s mmHg/s" % (fmt(m["tasa_inflado"], 1), fmt(m["tasa_inflado_pico"], 1))),
        ("Sobreimpulso s/ objetivo", fmt(m["sobreimpulso_inflado"], 1, "mmHg")),
    ]))
    T.append(("Espera", [
        ("Duración", fmt(m["t_espera"], 2, "s")),
        ("Caída (fuga)", fmt(m["fuga_espera"], 2, "mmHg/s")),
    ]))
    T.append(("Desinflado", [
        ("Tiempo", fmt(m["t_desinflado"], 1, "s")),
        ("De → a", "%s → %s mmHg" % (fmt(m["p_ini_desinflado"], 0), fmt(m["p_fin_desinflado"], 0))),
        ("Tasa media", fmt(m["tasa_desinflado"], 2, "mmHg/s")),
        ("Objetivo", fmt(abs(p["slope_tgt"]), 1, "mmHg/s") if p.get("mode", 1) == 1 else "apertura fija"),
    ]))
    if p.get("mode", 1) == 1:
        T.append(("Control PID (±%.1f mmHg/s, ≥%g s)" % (p["band"], HOLD_BAND_S), [
            ("Tiempo de asentamiento", fmt(m["pid_t_asenta"], 1, "s") if m["pid_asienta"] else "no asienta"),
            ("Tiempo de subida (90 %)", fmt(m["pid_t_subida"], 1, "s")),
            ("Sobreimpulso", fmt(m["pid_sobreimpulso"], 0, "%")),
            ("Error RMS tras asentar", fmt(m["pid_rms"], 2, "mmHg/s")),
            ("IAE", fmt(m["pid_iae"], 1, "mmHg")),
            ("Tiempo dentro de banda", fmt(m["pid_pct_banda"], 0, "%")),
            ("Pendiente media ± σ", "%s ± %s" % (fmt(m["pid_media"], 2), fmt(m["pid_sigma"], 2))),
        ]))
    if "pas" in m:
        T.append(("Presión arterial (oscilometría)", [
            ("PAS / PAD", "%s / %s mmHg" % (fmt(m["pas"], 0), fmt(m["pad"], 0))),
            ("PAM · FC", "%s mmHg · %s lpm" % (fmt(m["pam"], 0), fmt(m["fc"], 0))),
            ("Estado", "válida" if m["osc_ok"] else ("dudosa: " + m.get("osc_msg", ""))[:30]),
        ]))
    T.append(("Energía y corriente", [
        ("Energía total", ("%s J = %s mWh" % (fmt(m["e_total_j"], 1), fmt(m["e_total_mwh"], 2))) if ina else nd),
        ("Inflado / espera / desinfl.", ("%s / %s / %s J" % (fmt(m["e_inflado_j"], 1), fmt(m["e_espera_j"], 2),
                                                           fmt(m["e_desinflado_j"], 1))) if ina else nd),
        ("Potencia media / pico", ("%s / %s W" % (fmt(m["p_medio_w"], 2), fmt(m["p_pico_w"], 2))) if ina else nd),
        ("Corriente media / pico", ("%s / %s mA" % (fmt(m["i_medio_ma"], 0), fmt(m["i_pico_ma"], 0))) if ina else nd),
        ("Corriente RMS", fmt(m["i_rms_ma"], 0, "mA") if ina else nd),
        ("Vbus mínimo (caída)", fmt(m["vbus_min"], 2, "V") if ina else nd),
        ("Energía por mmHg inflado", fmt(m["e_por_mmhg_mj"], 1, "mJ/mmHg") if ina else nd),
    ]))
    return T


def _filas_csv(m, p):
    unidades = {}
    out = []
    for sec, rows in tabla(m, p):
        for k, v in rows:
            out.append((sec, k, v))
    return out


# ------------------------------------------------------------------ figuras
def _fig(w, h, dpi=150):
    f = Figure(figsize=(w, h), dpi=dpi)
    FigureCanvasAgg(f)
    return f


def _sombrear(ax, m):
    for c in ("1", "2", "3"):
        r = m["R"].get(c)
        if r:
            ax.axvspan(r[0], r[1], color=PH_COL[int(c)], alpha=0.30, lw=0)


def _tabla_texto(ax, T, size=8.2):
    ax.axis("off")
    ax.set_xlim(0, 1)
    ax.set_ylim(0, 1)
    nrows = sum(len(r) + 1.6 for _, r in T)
    dy = min(0.034, 0.97 / nrows)
    y = 0.99
    for sec, rows in T:
        ax.text(0.0, y, sec, fontsize=size + 1.2, fontweight="bold", color="#0d3b66", va="top")
        ax.plot([0, 1], [y - dy * 0.95, y - dy * 0.95], color="#90a4ae", lw=0.6)
        y -= dy * 1.35
        for lab, val in rows:
            ax.text(0.0, y, lab, fontsize=size, va="top", color="#37474f")
            ax.text(1.0, y, val, fontsize=size, va="top", ha="right", fontweight="bold", color="#102a43")
            y -= dy
        y -= dy * 0.25


def fig_principal(d, m, p):
    t = d["t"]
    f = _fig(13.333, 7.5)
    gs = f.add_gridspec(3, 2, width_ratios=[2.35, 1], height_ratios=[3, 2.2, 2.4], left=0.06, right=0.985,
                        top=0.855, bottom=0.075, hspace=0.12, wspace=0.20)
    a1 = f.add_subplot(gs[0, 0])
    a2 = f.add_subplot(gs[1, 0], sharex=a1)
    a3 = f.add_subplot(gs[2, 0], sharex=a1)
    at = f.add_subplot(gs[:, 1])
    x1 = m["t_fin_ciclo"] + 3.0
    mm_ = d["mm"]
    a1.plot(t, mm_, color=C_DC, lw=1.3)
    a1.axhline(p["target"], color="#c62828", lw=0.9, ls="--")
    a1.text(x1 * 0.55, p["target"] + 2, "objetivo %g mmHg" % p["target"], color="#c62828", fontsize=8, va="bottom",
            ha="left")
    a1.set_ylim(min(0.0, float(np.nanmin(mm_)) ) - 6, p["target"] * 1.12)
    a1.set_ylabel("Presión DC [mmHg]")
    ac = d["ac"] - np.nanmedian(d["ac"])
    a2.plot(t, ac, color=C_AC, lw=0.6)
    a2.set_ylabel("Presión AC [mV]\n(sin offset)")
    if m["ina_disponible"]:
        a3.fill_between(t, d["pw"], color=C_PW, alpha=0.30, lw=0)
        a3.plot(t, d["pw"], color=C_PW, lw=0.9)
        a3.set_ylabel("Potencia [W]", color=C_PW)
        a3b = a3.twinx()
        a3b.plot(t, d["e_j"], color=C_EN, lw=1.6)
        a3b.set_ylabel("Energía acum. [J]", color=C_EN)
        a3b.spines["top"].set_visible(False)
        a3.set_ylim(0, max(np.nanmax(d["pw"]) * 1.1, 0.1))
    else:
        a3.text(0.5, 0.5, "INA219 no disponible: sin datos de potencia", transform=a3.transAxes, ha="center",
                color="#777")
        a3.set_ylabel("Potencia [W]")
    a3.set_xlabel("Tiempo desde el inicio del inflado [s]")
    for a in (a1, a2, a3):
        _sombrear(a, m)
        a.grid(True, alpha=0.25)
        a.spines["top"].set_visible(False)
        a.spines["right"].set_visible(False)
    a1.tick_params(labelbottom=False)
    a2.tick_params(labelbottom=False)
    a1.set_xlim(t[0] if t[0] > -1.5 else -1.0, x1)
    f.legend(handles=[Patch(color=PH_COL[k], alpha=0.5, label=PH_NAME[k]) for k in (1, 2, 3)], loc="lower right",
             fontsize=9, frameon=False, ncol=3, bbox_to_anchor=(0.745, 0.858))
    _tabla_texto(at, tabla(m, p))
    f.text(0.06, 0.945, "Prueba de ciclo de presión — %s" % (p.get("name") or "sin nombre"), fontsize=17,
           fontweight="bold", color="#0d3b66")
    sub = "%s · objetivo %g mmHg · bomba %g %% · %s · %s" % (
        p.get("fecha", ""), p["target"], p.get("pump_duty", 0),
        ("PID pendiente %.1f mmHg/s (Kp %g, Ki %g, Kd %g)" % (p["slope_tgt"], p.get("kp", 0), p.get("ki", 0), p.get("kd", 0)))
        if p.get("mode", 1) == 1 else "apertura fija %g %%" % p.get("fixed", 0),
        "Rshunt %.3f Ω" % p["rshunt"])
    f.text(0.06, 0.905, sub, fontsize=9.5, color="#546e7a")
    if p.get("notes"):
        f.text(0.06, 0.885, p["notes"][:150], fontsize=8.5, color="#78909c", style="italic")
    kp = [("Ciclo", fmt(m["t_ciclo"], 0, "s")), ("Inflado", fmt(m["t_inflado"], 1, "s")),
          ("Desinflado", fmt(m["t_desinflado"], 0, "s")),
          ("Asentamiento PID", fmt(m["pid_t_asenta"], 1, "s") if m["pid_asienta"] else "n/a"),
          ("Energía", fmt(m["e_total_j"], 0, "J") if m["ina_disponible"] else "n/d")]
    for i, (k, v) in enumerate(kp):
        x = 0.58 + i * 0.085
        f.text(x, 0.955, v, fontsize=14, fontweight="bold", color="#102a43", ha="left")
        f.text(x, 0.93, k, fontsize=8, color="#78909c", ha="left")
    return f


def fig_pid(d, m, p):
    t, sl, ap = d["t"], d["sl"], d["ap"]
    R3 = m["R"].get("3")
    f = _fig(13.333, 7.5)
    gs = f.add_gridspec(3, 1, height_ratios=[3, 1.6, 1.6], left=0.07, right=0.97, top=0.86, bottom=0.08, hspace=0.12)
    a1 = f.add_subplot(gs[0])
    a2 = f.add_subplot(gs[1], sharex=a1)
    a3 = f.add_subplot(gs[2], sharex=a1)
    if R3 is None:
        a1.text(0.5, 0.5, "Sin fase de desinflado", transform=a1.transAxes, ha="center")
        return f
    x0, x1 = R3[0] - 2, R3[1] + 3
    a1.plot(t, sl, color="#00695c", lw=1.1, label="pendiente medida (ventana %.1f s)" % p["win"])
    if p.get("mode", 1) == 1:
        a1.axhline(p["slope_tgt"], color="#c62828", lw=1.2, ls="--", label="referencia")
        a1.axhspan(p["slope_tgt"] - p["band"], p["slope_tgt"] + p["band"], color="#ef9a9a", alpha=0.25, lw=0,
                   label="banda ±%.1f" % p["band"])
        if m["pid_asienta"]:
            ts = R3[0] + m["pid_t_asenta"]
            for a in (a1, a2, a3):
                a.axvline(ts, color="#6a1b9a", lw=1.0, ls=":")
            a1.annotate("asienta: %.1f s" % m["pid_t_asenta"], (ts, p["slope_tgt"]), xytext=(8, -26),
                        textcoords="offset points", color="#6a1b9a", fontsize=10, fontweight="bold")
    a1.set_ylim(min(p["slope_tgt"] * 2.2, -4) if p["slope_tgt"] < 0 else -4, 1.5)
    a1.set_ylabel("Pendiente [mmHg/s]")
    a1.legend(loc="lower right", fontsize=9, frameon=False)
    a2.plot(t, ap, color="#5d4037", lw=1.1)
    a2.set_ylabel("Apertura de\nválvula [%]")
    err = sl - p["slope_tgt"]
    a3.plot(t, err, color="#455a64", lw=0.9)
    a3.axhline(0, color="#888", lw=0.6)
    a3.set_ylabel("Error [mmHg/s]")
    a3.set_xlabel("Tiempo desde el inicio del inflado [s]")
    a3.set_ylim(-3, 3)
    for a in (a1, a2, a3):
        a.axvline(R3[0], color="#555", lw=0.8)
        a.grid(True, alpha=0.25)
        a.spines["top"].set_visible(False)
        a.spines["right"].set_visible(False)
    a1.tick_params(labelbottom=False)
    a2.tick_params(labelbottom=False)
    a1.set_xlim(x0, x1)
    f.text(0.07, 0.94, "Seguimiento del PID de pendiente", fontsize=17, fontweight="bold", color="#0d3b66")
    s = ("Asentamiento %s · subida 90 %% %s · sobreimpulso %s · error RMS %s · IAE %s · en banda %s" % (
        fmt(m["pid_t_asenta"], 1, "s") if m["pid_asienta"] else "no asienta", fmt(m["pid_t_subida"], 1, "s"),
        fmt(m["pid_sobreimpulso"], 0, "%"), fmt(m["pid_rms"], 2, "mmHg/s"), fmt(m["pid_iae"], 1, "mmHg"),
        fmt(m["pid_pct_banda"], 0, "%")))
    f.text(0.07, 0.90, s, fontsize=10.5, color="#37474f")
    return f


def fig_tabla(m, p):
    f = _fig(13.333, 7.5)
    ax = f.add_axes([0.08, 0.05, 0.84, 0.82])
    T = tabla(m, p)
    half = (len(T) + 1) // 2
    ax.axis("off")
    f.text(0.08, 0.93, "Resumen numérico — %s" % (p.get("name") or ""), fontsize=17, fontweight="bold",
           color="#0d3b66")
    for k, part in enumerate((T[:half], T[half:])):
        sub = f.add_axes([0.08 + k * 0.46, 0.05, 0.40, 0.82])
        _tabla_texto(sub, part, size=10)
    return f


# ------------------------------------------------------------------ exportación
def exportar_prueba(d, m, p, carpeta):
    os.makedirs(carpeta, exist_ok=True)
    f1, f2, f3 = fig_principal(d, m, p), fig_pid(d, m, p), fig_tabla(m, p)
    f1.savefig(os.path.join(carpeta, "figura.png"), dpi=150)
    f2.savefig(os.path.join(carpeta, "pid.png"), dpi=150)
    with PdfPages(os.path.join(carpeta, "reporte.pdf")) as pdf:
        for f in (f1, f2, f3):
            pdf.savefig(f)
    with open(os.path.join(carpeta, "resumen.csv"), "w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["seccion", "metrica", "valor"])
        w.writerows(_filas_csv(m, p))
    out = {k: (None if isinstance(v, float) and not np.isfinite(v) else v) for k, v in m.items()}
    with open(os.path.join(carpeta, "resumen.json"), "w", encoding="utf-8") as fh:
        json.dump({"parametros": p, "metricas": out}, fh, indent=1, ensure_ascii=False, default=float)
    with open(os.path.join(carpeta, "datos.csv"), "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["t_s", "esp_ms", "mmHg", "dc_mV", "ac_mV", "fase", "bomba_pin_pct", "valvula_pin_pct",
                    "apertura_pct", "pendiente_mmHg_s", "shunt_uV", "vbus_mV", "I_mA", "P_mW", "E_J"])
        f_ = lambda v, nd: "" if not np.isfinite(v) else "%.*f" % (nd, v)
        for i in range(len(d["t"])):
            w.writerow([f_(d["t"][i], 4), "%d" % d["esp"][i], f_(d["mm"][i], 2), f_(d["dc"][i], 1), f_(d["ac"][i], 1),
                        "%d" % d["fase"][i], f_(d["bomba"][i], 1), f_(d["valv"][i], 1), f_(d["ap"][i], 1),
                        f_(d["sl"][i], 3), f_(d["sh"][i], 0), f_(d["vb"][i], 0), f_(d["i_a"][i] * 1e3, 2),
                        f_(d["pw"][i] * 1e3, 2), f_(d["e_j"][i], 4)])
    return carpeta


def fig_calibracion(res, gains, tx, ox, t, p, t_fit0, path, extra=""):
    """PNG del resultado de la calibración."""
    f = _fig(12, 7.5, 130)
    gs = f.add_gridspec(3, 1, height_ratios=[3, 1.4, 1.8], left=0.07, right=0.97, top=0.80, bottom=0.08, hspace=0.12)
    a1 = f.add_subplot(gs[0])
    a2 = f.add_subplot(gs[1], sharex=a1)
    a3 = f.add_subplot(gs[2], sharex=a1)
    a1.plot(res["tg"], res["zg"], color="#00695c", lw=1.0, label="tasa de caída medida")
    a1.plot(res["tg"], res["zfit"], color="#c62828", lw=1.4, label="modelo FOPDT ajustado")
    a1.set_ylabel("−pendiente [mmHg/s]")
    a1.legend(frameon=False, fontsize=9, loc="upper left")
    m = (tx >= t_fit0 - 4) & (tx <= res["tg"][-1])
    a2.step(tx[m], ox[m], where="post", color="#5d4037")
    a2.set_ylabel("Apertura [%]")
    a3.plot(t, p, color=C_DC, lw=1.0)
    a3.set_ylabel("Presión [mmHg]")
    a3.set_xlabel("Tiempo [s]")
    a1.set_xlim(t_fit0 - 4, res["tg"][-1] + 1)
    for a in (a1, a2, a3):
        a.grid(True, alpha=0.25)
        a.spines["top"].set_visible(False)
        a.spines["right"].set_visible(False)
    a1.tick_params(labelbottom=False)
    a2.tick_params(labelbottom=False)
    f.text(0.07, 0.94, "Calibración del PID de la válvula", fontsize=16, fontweight="bold", color="#0d3b66")
    f.text(0.07, 0.895, "K = %.4f (mmHg/s)/%%  ·  τ = %.2f s  ·  θ = %.2f s  ·  R² = %.2f  ·  P_ref = %.0f mmHg  ·  exponente de presión a = %.2f" % (
        res["K"], res["tau"], res["theta"], res["r2"], res["Pref"], res["a"]), fontsize=10, color="#37474f")
    f.text(0.07, 0.855, "Kp = %.2f   Ki = %.2f   Kd = %.1f   ·   asentamiento esperado ≈ %.1f s   %s" % (
        gains["kp"], gains["ki"], gains["kd"], gains["settle_est"], extra), fontsize=11, fontweight="bold",
        color="#102a43")
    f.savefig(path, dpi=130)
    return path
