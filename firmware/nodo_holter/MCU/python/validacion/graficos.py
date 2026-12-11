"""graficos.py - Las figuras de la validacion (PROTOCOLO_VALIDACION.md §7.2): una por prueba, eje de tiempo de la
sesion, bandas de color por condicion, ciclos de presion en gris. Las cifras de los cuadros salen de los mismos datos
que el grafico. Nunca se suaviza un maximo."""
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

import sesion  # noqa: E402

plt.rcParams.update({"font.size": 9.5, "axes.spines.top": False, "axes.spines.right": False, "axes.grid": True,
                     "grid.alpha": 0.25})
BLUE, ORANGE, RED, GRAY = "#1f4e79", "#f4a261", "#b00000", "#8d99a6"
BOX = dict(fc="w", ec="#cccccc")


def _fmt(v, nd=1, unit=""):
    return "--" if v is None or not np.isfinite(v) else ("%.*f%s" % (nd, v, unit)).replace(".", ",")


def bands(ax, nibp, labels=True, minutes=True):
    k = 60.0 if minutes else 1.0
    for b in sesion.BLOCKS:
        ax.axvspan(b.t0 / k, b.t1 / k, color=sesion.COLORS[b.name], zorder=0, lw=0)
        if labels:
            ax.text((b.t0 + b.t1) / 2 / k, 1.01, b.name, transform=ax.get_xaxis_transform(), ha="center",
                    va="bottom", fontsize=8, weight="bold")
    for i, (a, z) in enumerate(nibp):
        ax.axvspan(a / k, z / k, color=GRAY, alpha=0.55, zorder=0.5, lw=0)
        if labels:
            name = next((s[0] for s in sesion.PRESSURE_SLOTS if abs(s[1] - a) < 60), "P%d" % (i + 1))
            ax.text((a + z) / 2 / k, 0.98, name, transform=ax.get_xaxis_transform(), ha="center", va="top",
                    fontsize=7.5, color="w", weight="bold")
    ax.set_xlim(0, sesion.SESSION_S / k)
    ax.set_xticks(np.arange(0, sesion.SESSION_S / k + 1, 1 if minutes else 60))


def fig_cronograma(path):
    fig, ax = plt.subplots(figsize=(10, 2.1))
    for b in sesion.BLOCKS:
        ax.barh(0, (b.t1 - b.t0) / 60, left=b.t0 / 60, color=sesion.COLORS[b.name], edgecolor="w", height=0.6)
        ax.text((b.t0 + b.t1) / 120, 0.2, b.name, ha="center", va="center", fontsize=8.5, weight="bold")
    for name, t, _ in sesion.PRESSURE_SLOTS:
        ax.barh(-0.1, 1.3, left=t / 60, color=GRAY, edgecolor="w", height=0.28)
        ax.text(t / 60 + 0.65, -0.1, name, ha="center", va="center", fontsize=8, weight="bold", color="w")
    ax.set_yticks([])
    ax.set_xlim(0, sesion.SESSION_S / 60)
    ax.set_xticks(range(0, int(sesion.SESSION_S / 60) + 1))
    ax.grid(False)
    ax.spines["left"].set_visible(False)
    ax.set_xlabel("Tiempo desde Iniciar (min)")
    ax.set_title("Cronograma de la sesión (%d min): presión " % (sesion.SESSION_S // 60) +
                 ", ".join("%s %s (%d:%02d)" % (n, c.lower(), t // 60, t % 60) for n, t, c in sesion.PRESSURE_SLOTS),
                 loc="left")
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)


def fig_ecg(path, rows, summ, nibp):
    fig, ax = plt.subplots(figsize=(10, 4.4))
    bands(ax, nibp)
    ok = [w for w in rows if w["computable"]]
    nc = [w for w in rows if not w["computable"]]
    sp = [w for w in ok if not w["presion"]]
    cp = [w for w in ok if w["presion"]]
    ax.plot([(w["t0"] + w["t1"]) / 120 for w in sp], [w["snr_db"] for w in sp], "o", ms=5, color=BLUE,
            label="ventana de 30 s")
    ax.plot([(w["t0"] + w["t1"]) / 120 for w in cp], [w["snr_db"] for w in cp], "o", ms=5, mfc="w", mec=BLUE,
            mew=1.5, label="ventana con presión")
    y_nc = (min([w["snr_db"] for w in ok], default=0) - 3) if ok else 0
    if nc:
        ax.plot([(w["t0"] + w["t1"]) / 120 for w in nc], [y_nc] * len(nc), "x", ms=6, color="#777", label="no computable")
    for b in sesion.BLOCKS:
        s = summ.get(b.name)
        if s and np.isfinite(s["median"]):
            ax.hlines(s["median"], b.t0 / 60, b.t1 / 60, color="k", lw=2)
    ax.plot([], [], "k-", lw=2, label="mediana de la condición")
    txt = []
    for c in sesion.ECG_CONDITIONS:
        s = summ[c]
        txt.append("%s %s dB [%s–%s] (n=%d, no comp. %s %%; sin/con presión %s/%s)" % (
            c, _fmt(s["median"]), _fmt(s["p25"]), _fmt(s["p75"]), s["n"], _fmt(s["no_comp_pct"], 0),
            _fmt(s["sin_presion"]["median"]), _fmt(s["con_presion"]["median"])))
    ax.text(0.01, 0.03, "Mediana [P25–P75], todas las ventanas:\n" + "\n".join(txt), transform=ax.transAxes,
            ha="left", va="bottom", fontsize=7.5, bbox=BOX, linespacing=1.4)
    vals = [w["snr_db"] for w in ok] + ([y_nc] if nc else [])
    lo = min(vals, default=0) - 14
    ax.set_ylim(lo, max([w["snr_db"] for w in ok], default=20) + 4)
    ax.legend(loc="lower right", fontsize=7.5, frameon=True, framealpha=0.9, edgecolor="#cccccc")
    ax.set_xlabel("Tiempo desde Iniciar (min)")
    ax.set_ylabel("SNR (dB), ventana 30 s")
    ax.set_title("1 · Calidad del ECG — SNR por plantilla/residuo (0,5–40 Hz). Gris = ciclo de presión "
                 "(incluido; punto hueco)", loc="left", pad=14)
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)


def fig_presion(path, cycles, floor):
    order = {s[0]: i for i, s in enumerate(sesion.PRESSURE_SLOTS)}
    cyc = sorted(cycles, key=lambda c: order.get(c[0]["name"], 99))[:3]
    n = max(1, len(cyc))
    fig, axs = plt.subplots(1, n, figsize=(3.4 * n + 0.4, 3.8), sharey=True, squeeze=False)
    axs = axs[0]
    for ax, (row, se) in zip(axs, cyc):
        ax.axvspan(0, se["t"][-1] if len(se["t"]) else 1, color=sesion.COLORS.get(row["cond"], "#fff"), zorder=0, lw=0)
        ax.plot(se["t"], se["p_raw"], color=GRAY, lw=0.6, label="DC medido")
        if se["w"] is not None:
            i0, i1 = se["w"]
            tw = se["t"][i0:i1 + 1]
            ax.plot(tw, se["p_lp"][i0:i1 + 1], color=BLUE, lw=3.5, alpha=0.65, label="filtrada en W")
            ax.plot(tw, se["p_lp"][i0] - 3.0 * (tw - tw[0]), "k--", lw=1.3, label="ref. 3,0 mmHg/s")
        ax.set_title("%s · %s (min %.0f)" % (row["name"], row["cond"], row["t_start"] / 60), loc="left", fontsize=9.5,
                     weight="bold")
        if row["motivo"]:
            msg = row["motivo"]
        else:
            msg = "e_r = %s mmHg/s\nσ_r = %s mmHg/s" % (_fmt(row["e_r"], 2), _fmt(row["sigma_r"], 2))
        ax.text(0.97, 0.97, msg, transform=ax.transAxes, ha="right", va="top", fontsize=8.5, bbox=BOX)
        ax.set_xlabel("Tiempo del ciclo (s)")
        ax.set_ylim(bottom=0)
    axs[0].set_ylabel("Presión de manga (mmHg)")
    if cyc:
        axs[0].legend(loc="lower left", frameon=False, fontsize=7.5)
    fig.suptitle("2 · Presión — ¿sigue la rampa de 3,0 mmHg/s?   Ruido de piso (P1): σ_DC = %s mmHg"
                 % _fmt(floor, 2), x=0.01, ha="left", fontsize=10.5)
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)


def fig_sistema(path, summ, ser, nibp, crit_ms, deadline_ms):
    fig, (a1, a2) = plt.subplots(2, 1, figsize=(10, 4.8), sharex=True)
    bands(a1, nibp)
    bands(a2, nibp, labels=False)
    t = ser["ram_t"] / 60
    if len(t):
        a1.step(t, ser["ram_used"] / 1024, where="post", color=BLUE, lw=2, label="RAM ocupada (pico acumulado)")
    a1.axhline(summ["ram_static_b"] / 1024, color="#555", ls=":", label="RAM reservada %s KB"
               % _fmt(summ["ram_static_b"] / 1024, 1))
    top = max(summ["ram_static_b"], summ["ram_peak_b"]) / 1024
    a1.set_ylim(0, top * 1.15 if top else 1)
    a1.set_ylabel("KB (de 256)")
    a1.legend(loc="lower right", frameon=False, fontsize=8)
    xr = sesion.SESSION_S / 60 - 0.2
    a1.text(xr, summ["ram_peak_b"] / 1024 + top * 0.03, "pico %s KB (%s %%)" % (_fmt(summ["ram_peak_b"] / 1024),
            _fmt(summ["ram_peak_pct"], 0)), ha="right", fontsize=8.5, weight="bold")
    a1.set_title("3 y 4 · Sistema — RAM ocupada y latencia máxima de escritura SD", loc="left", pad=14)
    has = ser["sd_n"] > 0
    a2.vlines(ser["sd_t"][has] / 60, 0, ser["sd_max"][has], color=BLUE, lw=1.4)
    a2.axhline(crit_ms, color="#e76f51", ls="--", lw=1.2)
    a2.text(xr, crit_ms * 0.75, "criterio %s s" % _fmt(crit_ms / 1000), color="#e76f51", fontsize=8, ha="right",
            va="top")
    a2.axhline(deadline_ms, color=RED, lw=1.2)
    a2.text(xr, deadline_ms * 1.12, "holgura de la cola con NIBP %s s" % _fmt(deadline_ms / 1000), color=RED,
            fontsize=8, ha="right", va="bottom")
    a2.set_yscale("symlog", linthresh=10)
    a2.set_ylim(0, deadline_ms * 2.5)
    a2.set_ylabel("L_SD máx / 10 s (ms)")
    if np.isfinite(summ["l_max_ms"]):
        a2.text(summ["l_max_t"] / 60, summ["l_max_ms"] * 1.35, "máx %s ms" % _fmt(summ["l_max_ms"]), ha="center",
                fontsize=8.5, weight="bold")
    a2.set_xlabel("Tiempo desde Iniciar (min)")
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)


def fig_ble(path, res, pm, nibp):
    fig, (a1, a2) = plt.subplots(2, 1, figsize=(10, 4.8), sharex=True, gridspec_kw={"height_ratios": [1, 1.6]})
    bands(a1, nibp)
    bands(a2, nibp, labels=False)
    m = np.array([r["minute"] for r in pm]) + 0.5
    lost = np.array([r["lost"] for r in pm])
    a1.bar(m, lost, width=0.7, color=RED)
    for x, v in zip(m, lost):
        if v:
            a1.text(x, v + 0.3, str(int(v)), ha="center", fontsize=8)
    a1.set_ylim(0, max(8, lost.max() * 1.9 if len(lost) else 8))   # espacio arriba para el cuadro
    a1.set_ylabel("Perdidos / min\n(de 300)")
    if "pdr_e2e" in res:
        lo, hi = res["ci_e2e"]
        txt = "Entrega e2e: %d / %d = %s %%  (IC95 %s–%s)" % (res["got_nav"], res["n_gen"], _fmt(100 * res["pdr_e2e"], 2),
                                                             _fmt(100 * lo, 2), _fmt(100 * hi, 2))
    else:
        lo, hi = res["ci_nodo"]
        txt = "Entrega MCU→Nodo: %d / %d = %s %%  (IC95 %s–%s)" % (res["got_nodo"], res["n_gen"],
                                                                 _fmt(100 * res["pdr_nodo"], 2), _fmt(100 * lo, 2),
                                                                 _fmt(100 * hi, 2))
    a1.text(0.5, 0.82, txt, transform=a1.transAxes, ha="center", va="top", fontsize=8.5, bbox=BOX)   # bajo P1..P3
    a1.set_title("5 · BLE — paquetes perdidos y latencia (mediana por minuto)", loc="left", pad=14)
    l1 = np.array([r["l1_med"] for r in pm])
    l2 = np.array([r["l2_med"] for r in pm])
    p99 = np.array([r["le_p99"] for r in pm])
    a2.bar(m, np.nan_to_num(l1), width=0.8, color=BLUE, label="BLE  MCU→Nodo")
    if np.isfinite(l2).any():
        a2.bar(m, np.nan_to_num(l2), width=0.8, bottom=np.nan_to_num(l1), color=ORANGE, label="Nodo→navegador")
        a2.plot(m, p99, "_", ms=9, mew=2, color="k", label="P99 extremo a extremo")
        ymax = np.nanmax(p99) * 1.25 if np.isfinite(p99).any() else 300
        txt2 = "Mediana: BLE %s ms + Nodo→nav. %s ms = %s ms   ·   P99 e2e %s ms" % (
            _fmt(res.get("l1_median")), _fmt(res.get("l2_median")), _fmt(res.get("le_median")), _fmt(res.get("le_p99")))
    else:
        ymax = np.nanmax(l1) * 1.5 if np.isfinite(l1).any() else 100
        txt2 = "Mediana BLE %s ms · P99 %s ms" % (_fmt(res.get("l1_median")), _fmt(res.get("l1_p99")))
    a2.set_ylim(0, ymax)
    a2.set_ylabel("Latencia (ms)")
    a2.set_xlabel("Tiempo desde Iniciar (min)")
    a2.legend(loc="upper left", frameon=False, fontsize=8, ncol=3)
    a2.text(0.995, 0.97, txt2, transform=a2.transAxes, ha="right", va="top", fontsize=8, bbox=BOX)
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    plt.close(fig)
