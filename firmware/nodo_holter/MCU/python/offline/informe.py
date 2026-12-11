"""informe.py - Salidas del offline (OFF-5 y OFF-6): CSV, figuras y un informe HTML autocontenido por sesion.

Archivos en la carpeta de salida:
    informe.html        todo junto (las figuras van incrustadas: se puede mandar como un solo archivo)
    resumen.json        cifras de la sesion (FC, calidad, concordancia, presion)
    ventanas.csv        una fila por ventana de 10 s: grado, puntaje, motivo, caracteristicas, FC
    latidos.csv         una fila por latido: muestra, hora, RR y FC (solo ventanas utilizables)
    presion.csv         una fila por ciclo: PAS/PAM/PAD por Yang (con y sin ajuste) y lo que informo el Holter
    figuras/*.png       vista general, ejemplos de calidad, histograma de FC y un grafico por ciclo de presion
"""
import base64
import csv
import html
import json
import os

import numpy as np

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

from . import calidad  # noqa: E402
from .datos import FS  # noqa: E402

# Paleta de referencia (skill dataviz): superficie clara, tinta, grilla recesiva; categoricos 1-3 (validados en
# todos los pares); estados reservados para el grado de calidad (siempre con su nombre en la leyenda).
SUP, TINTA, TINTA2, GRILLA = "#fcfcfb", "#0b0b0b", "#52514e", "#e4e3df"
S_OFF, S_HOLTER, S_PT = "#2a78d6", "#eb6834", "#1baf7a"
ESTADO = {"bueno": "#0ca30c", "aceptable": "#fab219", "inaceptable": "#d03b3b"}

plt.rcParams.update({
    "figure.facecolor": SUP, "axes.facecolor": SUP, "savefig.facecolor": SUP, "axes.edgecolor": GRILLA,
    "axes.labelcolor": TINTA2, "xtick.color": TINTA2, "ytick.color": TINTA2, "text.color": TINTA,
    "axes.grid": True, "grid.color": GRILLA, "grid.linewidth": 0.6, "axes.spines.top": False,
    "axes.spines.right": False, "font.size": 9, "axes.titlesize": 10, "axes.titleweight": "bold",
    "legend.frameon": False, "lines.linewidth": 1.2,
})


def _horas(ses, t_s):
    return np.asarray(t_s) / 3600.0


def _fmt_eje_horas(ax, ses):
    import matplotlib.ticker as mt
    ini = ses.inicio_epoch % 86400

    def f(x, _):
        s = int(ini + x * 3600) % 86400
        return "%02d:%02d" % (s // 3600, (s % 3600) // 60)
    ax.xaxis.set_major_formatter(mt.FuncFormatter(f))
    ax.set_xlabel("hora")


def fig_vista_general(ses, res, ruta):
    e = res["ecg"]
    fig, axs = plt.subplots(3, 1, figsize=(11, 6.2), sharex=True, gridspec_kw=dict(height_ratios=[3, 0.6, 2.2]))
    ax = axs[0]
    if len(e["fc"]):
        ax.plot(_horas(ses, e["t_fc"]), e["fc"], ".", ms=1.5, color=S_OFF, alpha=0.25, label="FC latido a latido")
        bins = np.arange(0, ses.duracion_s + 60, 60)
        k = np.digitize(e["t_fc"], bins)
        tm = [(bins[i - 1] + 30) for i in np.unique(k) if np.sum(k == i) >= 5]
        fm = [np.median(e["fc"][k == i]) for i in np.unique(k) if np.sum(k == i) >= 5]
        ax.plot(_horas(ses, tm), fm, "-", color=S_OFF, lw=1.6, label="mediana por minuto")
        ax.legend(loc="upper right", fontsize=8)
    ax.set_ylabel("FC [lpm]")
    ax.set_title("Frecuencia cardiaca (solo ventanas utilizables) - detector: %s" % e["resumen"]["detector"])
    ax = axs[1]
    for (a, b), g in zip(e["ventanas"], e["grado"]):
        ax.axvspan(a / FS / 3600, b / FS / 3600, color=ESTADO[calidad.GRADOS[g]], lw=0)
    ax.set_yticks([])
    ax.grid(False)
    ax.set_title("Calidad por ventana de 10 s", loc="left")
    from matplotlib.patches import Patch
    ax.legend(handles=[Patch(color=ESTADO[g], label=g) for g in calidad.GRADOS], ncol=3, loc="upper right",
              bbox_to_anchor=(1, 2.1), fontsize=8)
    ax = axs[2]
    hay = False
    for f in res["presion"]:
        t = f["t0_s"] / 3600
        if np.isfinite(f["pas"]):
            ax.plot([t, t], [f["pad"], f["pas"]], "-", color=S_OFF, lw=2.5, solid_capstyle="round")
            ax.plot(t, f["pam"], "o", color=S_OFF, ms=5)
            hay = True
        if f.get("holter_pas"):
            ax.plot([t + 0.004, t + 0.004], [f["holter_pad"], f["holter_pas"]], "-", color=S_HOLTER, lw=2.5,
                    solid_capstyle="round")
            hay = True
        if not np.isfinite(f["pas"]) and not f.get("holter_pas"):
            ax.plot(t, 0, "x", color=TINTA2, ms=8)
    ax.set_ylabel("mmHg")
    ax.set_title("Presion por ciclo: PAD-PAS (barra) y PAM (punto); x = ciclo sin lectura")
    if hay:
        from matplotlib.lines import Line2D
        ax.legend(handles=[Line2D([], [], color=S_OFF, lw=2.5, label="offline (Yang 0,5 / 0,7)"),
                           Line2D([], [], color=S_HOLTER, lw=2.5, label="Holter (0,70 / 0,65)")], fontsize=8,
                  loc="upper right")
    _fmt_eje_horas(axs[2], ses)
    fig.tight_layout()
    fig.savefig(ruta, dpi=130)
    plt.close(fig)


def fig_ejemplos_calidad(ses, res, ruta):
    e = res["ecg"]
    fig, axs = plt.subplots(3, 1, figsize=(11, 6.5))
    for ax, g in zip(axs, range(3)):
        idx = np.flatnonzero(e["grado"] == g)
        nombre = calidad.GRADOS[g]
        if len(idx) == 0:
            ax.text(0.5, 0.5, "sin ventanas %s" % nombre, ha="center", va="center", transform=ax.transAxes,
                    color=TINTA2)
            ax.set_title(nombre.capitalize(), loc="left")
            continue
        p = e["puntaje"][idx]
        k = idx[np.argsort(np.nan_to_num(p, nan=-1e9))[len(idx) // 2]]
        a, b = e["ventanas"][k]
        t = np.arange(a, b) / FS - a / FS
        ax.plot(t, e["xf"][a:b], color=TINTA, lw=0.8)
        for arr, col, mk, lab in ((e["r"], S_OFF, "o", "offline"), (e["holter"], S_HOLTER, "v", "Holter")):
            rr = arr[(arr >= a) & (arr < b)]
            if len(rr):
                y = np.nanmax(np.abs(e["xf"][a:b])) * (1.08 if mk == "o" else 1.22)
                ax.plot(rr / FS - a / FS, np.full(len(rr), y), mk, color=col, ms=6, label=lab)
        fila = e["filas_ventanas"][k]
        ax.set_title("%s - %s, puntaje %.3f%s" % (nombre.capitalize(), fila["hora"], fila["puntaje"],
                     (" - " + fila["motivo"]) if fila["motivo"] else ""), loc="left")
        ax.set_ylabel("mV")
        ax.legend(loc="lower right", fontsize=8, ncol=2)
    axs[-1].set_xlabel("s")
    fig.tight_layout()
    fig.savefig(ruta, dpi=130)
    plt.close(fig)


def fig_hist_fc(res, ruta):
    fc = res["ecg"]["fc"]
    fig, ax = plt.subplots(figsize=(6, 3.2))
    if len(fc):
        ax.hist(fc, bins=np.arange(25, 225, 2), color=S_OFF, edgecolor=SUP, linewidth=0.5)
    ax.set_xlabel("FC [lpm]")
    ax.set_ylabel("latidos")
    ax.set_title("Distribucion de la FC latido a latido")
    fig.tight_layout()
    fig.savefig(ruta, dpi=130)
    plt.close(fig)


def fig_ciclo(fila, ser, ruta):
    fig, axs = plt.subplots(1, 3, figsize=(12, 3.4), gridspec_kw=dict(width_ratios=[1.2, 1.2, 1]))
    if ser["t"] is None:
        plt.close(fig)
        return False
    t = ser["t"] - ser["t"][0]
    ax = axs[0]
    ax.plot(t, ser["p"], color=TINTA, lw=0.9)
    if ser["ventana"]:
        i0, i1 = ser["ventana"]
        ax.axvspan(t[i0], t[i1], color=S_OFF, alpha=0.08, lw=0)
    ax.set_xlabel("s")
    ax.set_ylabel("mmHg")
    ax.set_title("Manga (desinflado sombreado)")
    ax = axs[1]
    if ser["ventana"]:
        i0, i1 = ser["ventana"]
        ax.plot(t[i0:i1 + 1], ser["osc"][i0:i1 + 1], color=TINTA, lw=0.7)
        if ser["picos"] is not None and len(ser["picos"]):
            ax.plot(t[ser["picos"]], ser["osc"][ser["picos"]], "o", ms=3.5, color=S_OFF, label="pico")
            ax.plot(t[ser["pies"]], ser["osc"][ser["pies"]], "o", ms=3.5, color=S_HOLTER, label="pie")
            ax.legend(fontsize=8, loc="upper left", ncol=2)
    ax.set_xlabel("s")
    ax.set_title("Oscilaciones 0,5-5 Hz")
    ax = axs[2]
    if ser["P"] is not None:
        ax.plot(ser["P"], ser["R"], "o", ms=3.5, color=S_OFF, alpha=0.6, label="pulsos")
        if ser["curva"] is not None:
            ax.plot(ser["curva"][0], ser["curva"][1], color=S_OFF, lw=1.8, label="polinomio 6.o orden")
        for v, n in ((fila["pas"], "PAS"), (fila["pam"], "PAM"), (fila["pad"], "PAD")):
            if np.isfinite(v):
                ax.axvline(v, color=S_OFF, lw=0.8, ls="--")
                ax.text(v, 1.06, "%s %.0f" % (n, v), ha="center", fontsize=8, color=TINTA)
        for v in (fila.get("holter_pas"), fila.get("holter_pad")):
            if v:
                ax.axvline(v, color=S_HOLTER, lw=0.8, ls=":")
        ax.axhline(0.5, color=GRILLA, lw=0.8)
        ax.axhline(0.7, color=GRILLA, lw=0.8)
        ax.set_ylim(0, 1.15)
        ax.invert_xaxis()
        ax.legend(fontsize=7, loc="upper left", bbox_to_anchor=(0, 0.94))
    ax.set_xlabel("presion de manga [mmHg]")
    ax.set_title("Envolvente (naranjo punteado: Holter)")
    fig.suptitle("Ciclo %d - %s%s" % (fila["ciclo"], fila["hora"], (" - " + fila["motivo"]) if fila["motivo"] else ""),
                 x=0.01, ha="left", fontsize=10, fontweight="bold")
    fig.tight_layout()
    fig.savefig(ruta, dpi=120)
    plt.close(fig)
    return True


def _csv(ruta, filas):
    if not filas:
        open(ruta, "w").close()
        return
    with open(ruta, "w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=list(filas[0].keys()))
        w.writeheader()
        for r in filas:
            w.writerow({k: ("" if (isinstance(v, float) and not np.isfinite(v)) or v is None else
                            (round(v, 4) if isinstance(v, float) else v)) for k, v in r.items()})


def _num(v, fmt="%.0f"):
    return "&ndash;" if v is None or (isinstance(v, float) and not np.isfinite(v)) else fmt % v


def _hms(s):
    s = int(round(s))
    return "%d h %02d min" % (s // 3600, (s % 3600) // 60) if s >= 3600 else "%d min %02d s" % (s // 60, s % 60)


def escribir(ses, res, out):
    os.makedirs(os.path.join(out, "figuras"), exist_ok=True)
    e = res["ecg"]
    rs = e["resumen"]
    _csv(os.path.join(out, "ventanas.csv"), e["filas_ventanas"])
    lat = []
    utiliz = e["utilizable"]
    for i, ri in enumerate(e["r"]):
        lat.append(dict(muestra=int(ri), t_s=ri / FS, hora=ses.hora(ri / FS)))
    rr_map = {int(round(t * FS)): (rr, fc) for t, rr, fc in zip(e["t_fc"], e["rr"], e["fc"])}
    for d in lat:
        rr, fc = rr_map.get(d["muestra"], (np.nan, np.nan))
        d.update(rr_s=rr, fc_lpm=fc)
    _csv(os.path.join(out, "latidos.csv"), lat)
    _csv(os.path.join(out, "presion.csv"), res["presion"])
    figs = []
    p = os.path.join(out, "figuras", "1_vista_general.png")
    fig_vista_general(ses, res, p)
    figs.append(("Vista general", p))
    p = os.path.join(out, "figuras", "2_calidad_ejemplos.png")
    fig_ejemplos_calidad(ses, res, p)
    figs.append(("Ejemplo de ventana por grado de calidad (la de puntaje mediano)", p))
    p = os.path.join(out, "figuras", "3_fc_histograma.png")
    fig_hist_fc(res, p)
    figs.append(("Distribucion de la FC", p))
    for fila, ser in zip(res["presion"], res["presion_series"]):
        p = os.path.join(out, "figuras", "4_ciclo_%02d.png" % fila["ciclo"])
        if fig_ciclo(fila, ser, p):
            figs.append(("Ciclo de presion %d" % fila["ciclo"], p))
    resumen = dict(archivo=os.path.basename(ses.ruta), inicio=ses.hora(0), duracion_s=ses.duracion_s,
                   firmware="%d.%d.%d" % tuple(ses.encabezado["fw"]), formato=ses.encabezado["version"],
                   ganancia_ecg=ses.ganancia, ecg={k: (None if isinstance(v, float) and not np.isfinite(v) else v)
                                                   for k, v in rs.items()},
                   presion=[{k: (None if isinstance(v, float) and not np.isfinite(v) else v) for k, v in f.items()}
                            for f in res["presion"]], avisos=res["avisos"])
    with open(os.path.join(out, "resumen.json"), "w", encoding="utf-8") as f:
        json.dump(resumen, f, ensure_ascii=False, indent=1, default=float)
    with open(os.path.join(out, "informe.html"), "w", encoding="utf-8") as f:
        f.write(_html(ses, res, figs))
    return resumen


def _img(ruta):
    with open(ruta, "rb") as f:
        return "data:image/png;base64," + base64.b64encode(f.read()).decode()


def _html(ses, res, figs):
    e = res["ecg"]
    rs = e["resumen"]
    h = html.escape
    tot_v = rs["s_bueno"] + rs["s_aceptable"] + rs["s_inaceptable"] or 1
    filas_p = ""
    for f in res["presion"]:
        filas_p += ("<tr><td>%d</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td>"
                    "<td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>") % (
            f["ciclo"], f["hora"], _num(f["pas"]), _num(f["pam"]), _num(f["pad"]),
            "%s / %s / %s" % (_num(f["pas_sin_ajuste"]), _num(f["pam_sin_ajuste"]), _num(f["pad_sin_ajuste"])),
            _num(f["holter_pas"]), _num(f["holter_pam"]), _num(f["holter_pad"]),
            "%d (%d desc.)" % (f["pulsos"], f["descartados"]), _num(f["tasa_mmhg_s"], "%.2f"),
            h(f["motivo"] or (f["holter_motivo"] or "")))
    avisos = "".join("<li>%s</li>" % h(a) for a in res["avisos"]) or "<li>Sin avisos.</li>"
    figs_html = "".join('<figure><img src="%s" alt="%s"><figcaption>%s</figcaption></figure>' % (_img(p), h(t), h(t))
                        for t, p in figs)
    pct = lambda s: 100.0 * s / tot_v
    return """<!DOCTYPE html><html lang="es"><head><meta charset="utf-8"><title>Holter - %(arch)s</title>
<style>
body{font-family:system-ui,-apple-system,"Segoe UI",sans-serif;background:%(sup)s;color:%(t1)s;max-width:1180px;margin:2rem auto;padding:0 1.2rem;line-height:1.45}
h1{font-size:1.5rem;margin-bottom:.2rem} h2{font-size:1.15rem;margin-top:2rem;border-bottom:1px solid %(g)s;padding-bottom:.3rem}
.sub{color:%(t2)s} table{border-collapse:collapse;font-size:.88rem;margin:.6rem 0} td,th{padding:.3rem .6rem;border-bottom:1px solid %(g)s;text-align:right}
th{color:%(t2)s;font-weight:600} td:first-child,th:first-child{text-align:left}
.tiles{display:flex;flex-wrap:wrap;gap:.8rem;margin:1rem 0} .tile{border:1px solid %(g)s;border-radius:8px;padding:.6rem .9rem;min-width:140px}
.tile b{display:block;font-size:1.4rem} .tile span{color:%(t2)s;font-size:.8rem}
figure{margin:1.2rem 0} img{max-width:100%%;border:1px solid %(g)s;border-radius:6px} figcaption{color:%(t2)s;font-size:.85rem}
.dot{display:inline-block;width:.7em;height:.7em;border-radius:50%%;margin-right:.35em;vertical-align:baseline}
.nota{color:%(t2)s;font-size:.85rem}
</style></head><body>
<h1>Procesamiento offline del Holter</h1>
<div class="sub">%(arch)s &middot; inicio %(ini)s &middot; %(dur)s &middot; firmware %(fw)s, formato v%(fmt)d &middot; no diagnostico</div>
<h2>Resumen</h2>
<div class="tiles">
<div class="tile"><span>FC media</span><b>%(fcm)s lpm</b></div>
<div class="tile"><span>FC max (mediana de 1 min)</span><b>%(fcx)s lpm</b><span>%(fcxt)s</span></div>
<div class="tile"><span>FC min (mediana de 1 min)</span><b>%(fcn)s lpm</b><span>%(fcnt)s</span></div>
<div class="tile"><span>Latidos con FC</span><b>%(nl)d</b></div>
<div class="tile"><span>ECG utilizable</span><b>%(util).0f %%</b><span>bueno + aceptable</span></div>
</div>
<h3>Avisos</h3><ul>%(avisos)s</ul>
<h2>ECG: calidad (Isolation Forest, ventanas de 10 s)</h2>
<table><tr><th>Grado</th><th>Tiempo</th><th>%%</th></tr>
<tr><td><span class="dot" style="background:%(cb)s"></span>Bueno</td><td>%(sb)s</td><td>%(pb).1f</td></tr>
<tr><td><span class="dot" style="background:%(ca)s"></span>Aceptable</td><td>%(sa)s</td><td>%(pa).1f</td></tr>
<tr><td><span class="dot" style="background:%(ci)s"></span>Inaceptable (descartado)</td><td>%(si)s</td><td>%(pi).1f</td></tr>
</table>
<p class="nota">Electrodo suelto %(suelto)s &middot; sin dato %(sindato)s &middot; saturado %(sat)s. Umbrales T1 = %(t1v)s, T2 = %(t2v)s (%(cal)s).</p>
<h2>ECG: deteccion de ondas R y FC</h2>
<table><tr><th>Detector</th><th>Latidos</th><th>Coinciden con el Holter (&plusmn;50 ms)</th><th>Solo offline</th><th>Solo Holter</th></tr>
<tr><td>%(det)s</td><td>%(nlat)d</td><td>%(vp)d</td><td>%(so)d</td><td>%(sh)d</td></tr></table>
<p class="nota">La FC se calcula solo entre latidos consecutivos dentro de ventanas buenas o aceptables con FC entre 25 y 220 lpm, descartando los RR a mas de 30 %% de la mediana de sus 9 vecinos. Max y min son medianas de 1 min.</p>
<h2>Presion arterial por ciclo</h2>
<p class="nota">Offline: metodo de Yang et al. (polinomio de 6.o orden; PAS al 0,5 y PAD al 0,7). Holter: su propio metodo en linea (0,70 / 0,65). Son metodos distintos: se muestran lado a lado, no se promedian.</p>
<table><tr><th>Ciclo</th><th>Hora</th><th>PAS</th><th>PAM</th><th>PAD</th><th>Sin ajuste PAS/PAM/PAD</th><th>Holter PAS</th><th>PAM</th><th>PAD</th><th>Pulsos</th><th>Desinflado mmHg/s</th><th>Observacion</th></tr>
%(filas_p)s</table>
<h2>Figuras</h2>%(figs)s
<p class="nota">Archivos: ventanas.csv, latidos.csv, presion.csv, resumen.json y figuras/ en esta misma carpeta.</p>
</body></html>""" % dict(
        arch=h(os.path.basename(ses.ruta)), sup=SUP, t1=TINTA, t2=TINTA2, g=GRILLA, ini=ses.hora(0),
        dur=_hms(ses.duracion_s), fw="%d.%d.%d" % tuple(ses.encabezado["fw"]), fmt=ses.encabezado["version"],
        fcm=_num(rs["fc_media"]), fcx=_num(rs["fc_max"]), fcn=_num(rs["fc_min"]),
        fcxt=ses.hora(rs["fc_max_t"]) if np.isfinite(rs.get("fc_max_t", np.nan)) else "",
        fcnt=ses.hora(rs["fc_min_t"]) if np.isfinite(rs.get("fc_min_t", np.nan)) else "",
        nl=rs["latidos_con_fc"], util=100.0 * (rs["s_bueno"] + rs["s_aceptable"]) / tot_v, avisos=avisos,
        cb=ESTADO["bueno"], ca=ESTADO["aceptable"], ci=ESTADO["inaceptable"],
        sb=_hms(rs["s_bueno"]), sa=_hms(rs["s_aceptable"]), si=_hms(rs["s_inaceptable"]),
        pb=pct(rs["s_bueno"]), pa=pct(rs["s_aceptable"]), pi=pct(rs["s_inaceptable"]),
        suelto=_hms(rs["s_suelto"]), sindato=_hms(rs["s_sin_dato"]), sat=_hms(rs["s_saturado"]),
        t1v=_num(rs["calidad_t1"], "%.3f"), t2v=_num(rs["calidad_t2"], "%.3f"),
        cal="calibrados con etiquetas" if rs["calidad_calibrada"] else "provisorios, sin calibrar",
        det=h(rs["detector"]), nlat=rs["latidos"], vp=rs["concord_holter"], so=rs["solo_offline"],
        sh=rs["solo_holter"], filas_p=filas_p, figs=figs_html)
