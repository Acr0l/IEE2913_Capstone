"""etiquetas.py - Preparar las etiquetas que el offline necesita de personas: calidad de ventanas y ondas R.

1) Calidad (para fijar T1/T2 del Isolation Forest, como Xu et al. con su conjunto de validacion):
       python -m offline etiquetar-calidad S.BIN --out etiq/ [--n 200]
   Escribe etiq/calidad.csv (una fila por ventana elegida, columna `etiqueta` VACIA) y hojas PNG con 12 ventanas
   cada una (etiq/calidad_hoja_NN.png; el numero de panel esta en el CSV). Se completa `etiqueta` con B, A o I:
       B (bueno)       P, QRS y T visibles y claras;
       A (aceptable)   ruido visible pero todos los QRS se reconocen;
       I (inaceptable) algun QRS no se reconoce, o mas de 2 s sin senal / electrodo suelto.
   (Mismas tres clases de Xu et al. y de BUT QDB.) Las ventanas se eligen repartidas por puntaje del modelo, para
   que haya de los tres grados aunque la sesion sea casi toda limpia.

2) Ondas R (para entrenar la CNN):
       python -m offline etiquetar-picos S.BIN --out etiq/
   Escribe etiq/picos.csv con candidatas: las R de Pan-Tompkins y las que marco el Holter. Donde ambos coinciden
   (+-50 ms) la fila queda `estado = ok`; donde solo uno la ve queda `revisar`, y las ventanas con algo por revisar
   salen en hojas PNG (etiq/picos_hoja_NN.png). Para cada `revisar` se cambia el estado a `ok` (es una R) o `no`
   (no lo es); una R que ninguno vio se agrega como fila nueva con `estado = ok`. Al entrenar, una ventana con
   algun `revisar` pendiente o de calidad inaceptable se ignora entera.
"""
import csv
import os

import numpy as np

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

from . import analisis, calidad, ecg  # noqa: E402
from .datos import FS  # noqa: E402
from .informe import S_HOLTER, S_PT, TINTA  # noqa: E402

PANELES = 12


def _hojas(prefijo, ses, xf, ventanas, marcas, titulos):
    rutas = []
    for h in range(0, len(ventanas), PANELES):
        bloque = ventanas[h:h + PANELES]
        fig, axs = plt.subplots(len(bloque), 1, figsize=(11, 1.25 * len(bloque) + 0.4), squeeze=False)
        for k, ((a, b), ax) in enumerate(zip(bloque, axs[:, 0])):
            t = np.arange(a, b) / FS
            ax.plot(t, xf[a:b], color=TINTA, lw=0.7)
            for arr, col, mk in marcas:
                rr = arr[(arr >= a) & (arr < b)]
                if len(rr):
                    ax.plot(rr / FS, np.nan_to_num(xf[rr]), mk, color=col, ms=5)
            ax.set_ylabel(str(h + k + 1), rotation=0, labelpad=14, fontweight="bold")
            ax.set_yticks([])
            ax.set_title(titulos[h + k], loc="left", fontsize=8)
            ax.tick_params(labelsize=7)
        fig.tight_layout()
        ruta = "%s_hoja_%02d.png" % (prefijo, h // PANELES + 1)
        fig.savefig(ruta, dpi=110)
        plt.close(fig)
        rutas.append(ruta)
    return rutas


def calidad_csv(ses, out, n=200, modelo=None, semilla=0):
    os.makedirs(out, exist_ok=True)
    e = analisis.procesar_ecg(ses, modelo)
    p = e["puntaje"]
    rng = np.random.default_rng(semilla)
    idx = np.arange(len(p))
    if len(idx) > n:
        orden = idx[np.argsort(np.nan_to_num(p, nan=-1e9))]
        estratos = np.array_split(orden, 5)
        idx = np.sort(np.concatenate([rng.choice(s, min(len(s), n // 5), replace=False) for s in estratos if len(s)]))
    ventanas = [e["ventanas"][i] for i in idx]
    titulos = ["%s  (inicio %.0f s)" % (ses.hora(a / FS), a / FS) for a, _ in ventanas]
    hojas = _hojas(os.path.join(out, "calidad"), ses, e["xf"], ventanas, [(e["r_pt"], S_PT, "o")], titulos)
    ruta = os.path.join(out, "calidad.csv")
    with open(ruta, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["archivo", "hoja", "panel", "inicio_s", "hora", "puntaje", "grado_modelo", "etiqueta"])
        for k, (i, (a, _)) in enumerate(zip(idx, ventanas)):
            w.writerow([os.path.basename(ses.ruta), k // PANELES + 1, k % PANELES + 1, "%.3f" % (a / FS),
                        ses.hora(a / FS), "%.4f" % p[i], calidad.GRADOS[e["grado"][i]], ""])
    return ruta, hojas


def picos_csv(ses, out, tol_s=0.05):
    os.makedirs(out, exist_ok=True)
    xf = ecg.filtrar(ses.ecg_mv)
    inv = ses.invalido
    r_pt = ecg.detectar_pan_tompkins(xf, inv)
    r_h = np.flatnonzero(ses.latido_holter)
    tol = int(tol_s * FS)
    filas = []
    usados = set()
    for v in r_pt:
        j = np.searchsorted(r_h, v)
        cerca = [int(r_h[k]) for k in (j - 1, j) if 0 <= k < len(r_h) and abs(int(r_h[k]) - v) <= tol]
        if cerca:
            usados.add(cerca[0])
            filas.append((int(v), "ambos", "ok"))
        else:
            filas.append((int(v), "pan-tompkins", "revisar"))
    for v in r_h:
        if int(v) not in usados and not inv[v]:
            filas.append((int(v), "holter", "revisar"))
    filas.sort()
    ruta = os.path.join(out, "picos.csv")
    with open(ruta, "w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(["muestra", "t_s", "hora", "fuente", "estado"])
        for m, fu, es in filas:
            w.writerow([m, "%.3f" % (m / FS), ses.hora(m / FS), fu, es])
    rev = sorted({int(m // (10 * FS)) for m, _, es in filas if es == "revisar"})
    ventanas = [(k * 10 * FS, min(ses.n, (k + 1) * 10 * FS)) for k in rev]
    titulos = ["%s  (inicio %.0f s)  circulo: Pan-Tompkins, triangulo: Holter" % (ses.hora(a / FS), a / FS)
               for a, _ in ventanas]
    hojas = _hojas(os.path.join(out, "picos"), ses, xf, ventanas, [(r_pt, S_PT, "o"), (r_h, S_HOLTER, "v")], titulos)
    return ruta, hojas, sum(1 for f in filas if f[2] == "revisar")


def leer_picos(ruta):
    """(r_ok, r_pendientes) desde picos.csv."""
    ok, pend = [], []
    with open(ruta, newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            es = (row.get("estado") or "").strip().lower()
            m = int(float(row["muestra"]))
            if es == "ok":
                ok.append(m)
            elif es == "revisar":
                pend.append(m)
    return np.unique(np.array(ok, int)), np.unique(np.array(pend, int))


def registro_desde_bin(ses, ruta_picos, ruta_calidad=None):
    """Registro de entrenamiento de la CNN: senal filtrada, R aceptadas y lo que se ignora (muestras no validas,
    ventanas con algo por revisar y ventanas etiquetadas inaceptables)."""
    from .cnn import Registro
    xf = ecg.filtrar(ses.ecg_mv)
    ok, pend = leer_picos(ruta_picos)
    ign = ses.invalido.copy()
    w = 10 * FS
    for m in pend:
        k = m // w
        ign[k * w:(k + 1) * w] = True
    if ruta_calidad:
        for ini, g in calidad.leer_etiquetas(ruta_calidad).items():
            if g == 2:
                a = int(round(ini * FS))
                ign[a:a + w] = True
    return Registro(xf, ok, ign, nombre=os.path.basename(ses.ruta))
