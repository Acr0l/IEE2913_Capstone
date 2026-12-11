#!/usr/bin/env python3
"""sintetico.py - Sesion SINTETICA de 15 min con resultados CONOCIDOS, en los mismos formatos que la real:
.BIN del build de prueba (sd_format.h), log serial del Nodo (lineas R) y CSV del navegador (test_mode.js).

La usan las pruebas (test_validacion.py) para comprobar que el pipeline recupera lo que se puso, y sirve para ver el
informe sin hardware:
    python sintetico.py demo/ && python informe.py --bin demo/S.BIN --nodo demo/nodo.log --nav demo/nav.csv --out demo/res
"""
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ecg_snr  # noqa: E402
import sesion  # noqa: E402
from holter_bin import (EVT_CYCLE_END, EVT_CYCLE_START, EVT_TEST, FS, OUT_VALID, PRS_DECIM, TEST_MARKER, TEST_RAM,  # noqa: E402
                        TEST_SD, Writer)

MV_PER_CODE = 0.219727
ECG_MID = 8192.0


def beat_shape(L, rr):
    """Latido sintetico (codigos ADC) de L muestras con la R en la muestra round(rr/3): P, QRS y T gaussianas."""
    t = (np.arange(L) - round(rr / 3.0)) / FS
    g = lambda mu, sd, a: a * np.exp(-0.5 * ((t - mu) / sd) ** 2)
    return (g(-0.16, 0.025, 40) + g(-0.025, 0.008, -60) + g(0.0, 0.010, 450) + g(0.025, 0.008, -90)
            + g(0.22, 0.045, 110))


def ecg_clean(n, hr, rr_jitter=0.0, seed=0):
    """(senal en codigos sin ruido, posiciones R)."""
    rng = np.random.default_rng(seed)
    rr0 = 60.0 / hr * FS
    x = np.zeros(n)
    r = []
    pos = rr0 * 0.6
    while pos < n - rr0:
        r.append(int(round(pos)))
        pos += rr0 * (1 + rr_jitter * rng.uniform(-1, 1))
    L = int(rr0 * 1.6)
    shape = beat_shape(L, rr0)
    pre = int(round(rr0 / 3.0))
    for ri in r:
        a, b = ri - pre, ri - pre + L
        sa, sb = max(0, a), min(n, b)
        x[sa:sb] += shape[sa - a:sb - a]
    return x, np.array(r, int)


def true_snr(clean, noise, r, s0, s1):
    """SNR verdadero de la ventana (dB): plantilla de la senal LIMPIA filtrada vs potencia del ruido filtrado, con la
    misma segmentacion que el estimador."""
    cf = ecg_snr.bandpass(clean)
    nf = ecg_snr.bandpass(noise)
    rw = r[(r >= s0) & (r < s1)]
    rr = float(np.median(np.diff(rw)))
    pre, post = int(round(rr / 3)), int(round(2 * rr / 3))
    segs = [cf[i - pre:i + post] for i in rw if i - pre >= s0 and i + post <= s1]
    t = np.mean(segs, axis=0)
    return 10 * np.log10(np.mean(t ** 2) / np.mean(nf[s0:s1] ** 2))


def noise_for_snr(clean, r, n, target_db, s0, s1, seed=1):
    rng = np.random.default_rng(seed)
    w = rng.standard_normal(n)
    cur = true_snr(clean, w, r, s0, s1)
    return w * 10 ** ((cur - target_db) / 20.0)


def pressure_cycle(t_start_s, rate=3.0, osc_amp=0.0, osc_hz=0.15, sigma_zero=0.17, pulse=1.0, p_top=170.0,
                   zero_code=868.4, mmhg_per_code=MV_PER_CODE / 8.3333, seed=0):
    """(idx0, dc, ac) de un ciclo: auto-cero 1 s, inflado a 15 mmHg/s, retencion 3 s, desinflado a `rate` con arranque
    suave de 3 s (+ oscilacion lenta del lazo de amplitud osc_amp y pulso de 1,2 Hz), fin a 40 mmHg y vaciado."""
    rng = np.random.default_rng(seed)
    fs = FS // PRS_DECIM
    p = [np.zeros(fs)]                                       # auto-cero
    p.append(np.linspace(0, p_top, int(p_top / 15.0 * fs)))  # inflado
    p.append(np.full(3 * fs, p_top))                         # retencion
    t = np.arange(0, 120, 1.0 / fs)
    soft = np.where(t < 3, rate * t ** 2 / 6.0, rate * (t - 1.5))
    pd = p_top - soft + osc_amp * np.sin(2 * np.pi * osc_hz * t)
    pd = pd[: np.argmax(pd < 40.0) + 1]
    tt = np.arange(len(pd)) / fs
    pd = pd + pulse * np.exp(-((pd - 95) / 30) ** 2) * np.sin(2 * np.pi * 1.2 * tt) + 0.3 * np.sin(2 * np.pi * 10 * tt)
    p.append(pd)
    p.append(np.maximum(pd[-1] - 60.0 * np.arange(1, 4 * fs) / fs, 0.0))   # vaciado
    mmhg = np.concatenate(p)
    noise = rng.standard_normal(len(mmhg)) * sigma_zero
    dc = zero_code + (mmhg + noise) / mmhg_per_code
    ac = 8000 + 50 * np.sin(2 * np.pi * 1.2 * np.arange(len(mmhg)) / fs) + rng.standard_normal(len(mmhg)) * 3
    idx0 = int(round(t_start_s * FS / PRS_DECIM)) * PRS_DECIM
    return idx0, dc, ac, len(mmhg) / fs


def make_session(out_dir, seed=0, lost_frac=0.005, l1_ms=(2.0, 52.0), skew_ppm=40.0, nav_skew_ppm=30.0,
                 prs_rates=(3.0, 3.3, 3.0), ram_peak=94000, sd_max_ms=310.0):
    """Escribe S.BIN, nodo.log y nav.csv en out_dir. Devuelve un dict con la verdad."""
    os.makedirs(out_dir, exist_ok=True)
    rng = np.random.default_rng(seed)
    n = sesion.SESSION_S * FS
    truth = {}
    # ---- ECG: reposo limpio, ejercicio mas ruidoso y mas rapido, golpes con ruido fuerte ----
    x = np.zeros(n)
    r_all = []
    for b in sesion.BLOCKS:
        s0, s1 = sesion.sample_range(b.t0, b.t1)
        hr = {"Reposo": 70, "Ejercicio": 130, "Golpes": 75}[b.name]
        c, r = ecg_clean(s1 - s0, hr, 0.0, seed + s0)
        x[s0:s1] = c
        r_all.append(r + s0)
    r_all = np.concatenate(r_all)
    noise = rng.standard_normal(n)
    for b in sesion.BLOCKS:
        s0, s1 = sesion.sample_range(b.t0, b.t1)
        tgt = {"Reposo": 22.0, "Ejercicio": 14.0, "Golpes": 8.0}[b.name]
        cur = true_snr(x[s0:s1], noise[s0:s1], r_all[(r_all >= s0) & (r_all < s1)] - s0, 0, s1 - s0)
        noise[s0:s1] *= 10 ** ((cur - tgt) / 20.0)
        truth.setdefault("ecg_target", {})[b.name] = tgt
    code = ECG_MID + x + noise
    w = Writer()
    w.header()
    w.ecg(code)
    # ---- presion ----
    evs = [(5, EVT_TEST, TEST_MARKER, (sesion.TEST_PERIOD_S, 1, 7500))]
    truth["prs"] = []
    for (name, t0, cond), rate in zip(sesion.PRESSURE_SLOTS, prs_rates):
        idx0, dc, ac, dur = pressure_cycle(t0, rate=rate, seed=seed + t0)
        w.pressure(idx0, dc, ac)
        evs.append((t0, EVT_CYCLE_START, 1, (1700, 785, 0)))
        evs.append((int(t0 + dur), EVT_CYCLE_END, OUT_VALID, (int(dur * 10), int(rate * 100), 1700)))
        truth["prs"].append((name, rate, 0.17))
    # ---- sistema ----
    for k, t in enumerate(range(10, sesion.SESSION_S, 10)):
        lat = 8.0 + 3.0 * rng.random() + (25.0 if any(abs(t - s[1]) < 90 for s in sesion.PRESSURE_SLOTS) else 0.0)
        if t == 500:
            lat = sd_max_ms
        evs.append((t, EVT_TEST, TEST_SD, (int(round(lat * 10)), int(round(lat * 6)), 10)))
        ram = ram_peak - 2000 + min(2000, 40 * k)
        evs.append((t, EVT_TEST, TEST_RAM, ((ram + 15) // 16, 3000, 412)))
    truth["sd_max_ms"] = sd_max_ms
    truth["ram_peak"] = ((ram_peak + 15) // 16) * 16
    evs.sort(key=lambda e: e[0])
    w.events(evs)
    w.close(end_s=sesion.SESSION_S)
    w.save(os.path.join(out_dir, "S.BIN"))
    # ---- BLE ----
    n_pk = int(sesion.SESSION_S / 0.2)
    seq0 = 65000                                       # cruza la vuelta del contador de 16 bits a proposito
    k = np.arange(n_pk)
    t0_nodo_ms = 123456.0 + k * 200.0 * (1 + skew_ppm * 1e-6)
    L1 = rng.uniform(*l1_ms, n_pk)
    keep = rng.random(n_pk) >= lost_frac
    keep[0] = keep[-1] = True
    a_ms = t0_nodo_ms + L1
    with open(os.path.join(out_dir, "nodo.log"), "w") as f:
        f.write("2026-10-28T10:00:00.000\t#TEST,on\n")
        for i in np.flatnonzero(keep):
            f.write("2026-10-28T10:00:00.000\tR,%d,%d\n" % (int(round(a_ms[i] * 1000)), (seq0 + i) & 0xFFFF))
    # navegador: tick del Nodo cada 200 ms + WiFi 3 ms; reloj del navegador con desfase y deriva
    tick0 = 50.0
    send_ms = np.ceil((a_ms - tick0) / 200.0) * 200.0 + tick0 + 3.0
    off_ms, skew = -98765.0, nav_skew_ppm * 1e-6
    to_nav = lambda tn: (tn + off_ms) * (1 + skew)
    rows = ["# holter_test_nav v1", "kind,id,t_send_ms,t_recv_ms,t_nodo_us,seq"]
    for i in np.flatnonzero(keep):
        rows.append("rx,,,%.3f,,%d" % (to_nav(send_ms[i]), (seq0 + i) & 0xFFFF))
    t_ping = np.arange(t0_nodo_ms[0], t0_nodo_ms[-1], 1000.0)
    for j, tp in enumerate(t_ping):
        up, down = rng.uniform(1.5, 10), rng.uniform(1.5, 10)
        if j % 10 == 0:
            up = down = 1.5                              # una muestra limpia por bloque de 10 s
        rows.append("ping,%d,%.3f,%.3f,%d," % (j + 1, to_nav(tp - up), to_nav(tp + down), int(round(tp * 1000))))
    with open(os.path.join(out_dir, "nav.csv"), "w") as f:
        f.write("\n".join(rows) + "\n")
    truth.update(n_gen=n_pk, got=int(keep.sum()), L1=L1[keep] - L1[keep].min(), L1_min=float(L1[keep].min()),
                 L2=(send_ms - a_ms)[keep], seq0=seq0, lost_seq=((seq0 + np.flatnonzero(~keep)) & 0xFFFF))
    return truth


if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "demo"
    make_session(out)
    print("Sesión sintética en %s (S.BIN, nodo.log, nav.csv)" % out)
