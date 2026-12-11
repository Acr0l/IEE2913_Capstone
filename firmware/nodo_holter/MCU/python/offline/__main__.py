"""Procesamiento offline del Holter. Desde la carpeta MCU/python:

    python -m offline analizar S.BIN --out informe/ [--calidad modelo_calidad.joblib] [--cnn modelo_cnn.pt]
    python -m offline etiquetar-calidad S.BIN --out etiq/ [--n 200]
    python -m offline etiquetar-picos S.BIN --out etiq/
    python -m offline entrenar-calidad A.BIN B.BIN ... --etiquetas etiq/calidad.csv ... --out modelo_calidad.joblib
    python -m offline entrenar-cnn --par A.BIN etiq_a/picos.csv [--par B.BIN etiq_b/picos.csv] [--npz otro.npz]
                                   [--validacion C.BIN etiq_c/picos.csv] --out modelo_cnn.pt
    python -m offline sintetico demo/S.BIN [--min 20]

El .BIN puede ser el de la microSD o el que exporta el navegador (mismo formato). --ganancia-ecg es la ganancia del
AD8232 con que se grabo (1100 por defecto); solo cambia la escala en mV, no las detecciones.
"""
import argparse
import os
import sys
import time

from . import analisis, calidad, datos, etiquetas, informe


def _cargar(ruta, a):
    print("Leyendo %s ..." % ruta)
    return datos.cargar(ruta, ganancia=a.ganancia_ecg)


def cmd_analizar(a):
    t = time.time()
    ses = _cargar(a.bin, a)
    print("  %.1f min de ECG, %d ciclos de presion" % (ses.duracion_s / 60, len(ses.ciclos)))
    mc = calidad.ModeloCalidad.cargar(a.calidad) if a.calidad else None
    mn = None
    if a.cnn:
        from . import cnn
        if not cnn.hay_torch():
            sys.exit("--cnn requiere PyTorch (pip install torch)")
        mn = cnn.Modelo.cargar(a.cnn)
    res = analisis.procesar(ses, mc, mn)
    r = informe.escribir(ses, res, a.out)
    e = r["ecg"]
    print("  FC media %s lpm (%d latidos), utilizable %.0f %%, detector: %s" % (
        "%.0f" % e["fc_media"] if e["fc_media"] else "-", e["latidos_con_fc"],
        100 * (e["s_bueno"] + e["s_aceptable"]) / max(1, e["s_bueno"] + e["s_aceptable"] + e["s_inaceptable"]),
        e["detector"]))
    for p in r["presion"]:
        print("  ciclo %d %s: Yang %s/%s (PAM %s) | Holter %s/%s %s" % (
            p["ciclo"], p["hora"], _f(p["pas"]), _f(p["pad"]), _f(p["pam"]), _f(p["holter_pas"]),
            _f(p["holter_pad"]), p["motivo"] or ""))
    for av in r["avisos"]:
        print("  AVISO: " + av)
    print("Listo en %.1f s: %s" % (time.time() - t, os.path.join(a.out, "informe.html")))


def _f(v):
    return "-" if v is None else "%.0f" % v


def cmd_etiquetar_calidad(a):
    ses = _cargar(a.bin, a)
    mc = calidad.ModeloCalidad.cargar(a.calidad) if a.calidad else None
    ruta, hojas = etiquetas.calidad_csv(ses, a.out, a.n, mc)
    print("Completar la columna 'etiqueta' (B/A/I) de %s mirando %d hojas (%s ...)" % (ruta, len(hojas),
          os.path.basename(hojas[0]) if hojas else "-"))


def cmd_etiquetar_picos(a):
    ses = _cargar(a.bin, a)
    ruta, hojas, n = etiquetas.picos_csv(ses, a.out)
    print("%s: %d candidatas por revisar en %d hojas. Cambiar 'revisar' por 'ok' o 'no'." % (ruta, n, len(hojas)))


def cmd_entrenar_calidad(a):
    import numpy as np
    from . import ecg
    X_all, punt_lab = [], []
    sesiones = []
    for ruta in a.bins:
        ses = _cargar(ruta, a)
        xf = ecg.filtrar(ses.ecg_mv)
        r = ecg.detectar_pan_tompkins(xf, ses.invalido)
        vs, X, info = calidad.tabla(ses, xf, r)
        X_all.append(X)
        sesiones.append((os.path.basename(ruta), vs, X, info))
    m = calidad.ModeloCalidad().entrenar(np.vstack(X_all))
    print("Isolation Forest: %d ventanas sin etiquetar, %d arboles, %.0f %% de anomalias" % (
        m.n_entrenamiento, calidad.N_ARBOLES, 100 * calidad.CONTAMINACION))
    if a.etiquetas:
        lab_todas = calidad.leer_etiquetas_por_archivo(a.etiquetas)
        ys, ps = [], []
        for nombre, vs, X, info in sesiones:
            lab = dict(lab_todas.get("", {}), **lab_todas.get(nombre, {}))
            punt = m.puntaje(X)
            for (ini, _), p, inf in zip(vs, punt, info):
                k = round(ini / datos.FS, 3)
                if k in lab and calidad.regla_dura(inf) is None:
                    ys.append(lab[k])
                    ps.append(p)
        met = m.calibrar(ps, ys)
        print("Calibrado con %d ventanas etiquetadas: exactitud %.1f %%, balanceada %.1f %%, T1 %.4f, T2 %.4f" % (
            met["n_etiquetadas"], 100 * met["exactitud"], 100 * met["exactitud_balanceada"], m.t1, m.t2))
        print("Confusion (filas = etiqueta B/A/I, columnas = modelo):", met["confusion"])
    else:
        print("Sin --etiquetas: T1/T2 quedan provisorios.")
    m.guardar(a.out)
    print("Guardado: %s" % a.out)


def cmd_entrenar_cnn(a):
    from . import cnn
    if not cnn.hay_torch():
        sys.exit("entrenar-cnn requiere PyTorch (pip install torch)")
    regs = []
    for b, p in a.par or []:
        regs.append(etiquetas.registro_desde_bin(_cargar(b, a), p, a.calidad_csv))
    for z in a.npz or []:
        regs.append(cnn.desde_npz(z))
    if not regs:
        sys.exit("indicar al menos un --par BIN picos.csv o un --npz")
    val = [etiquetas.registro_desde_bin(_cargar(b, a), p) for b, p in (a.validacion or [])]
    print("Entrenando con %d registros (%d validacion), %d epocas ..." % (len(regs), len(val), a.epocas))
    m = cnn.entrenar(regs, val or None, epocas=a.epocas, lote=a.lote, aumento=a.aumento)
    m.guardar(a.out)
    if val:
        print("Validacion final:", cnn.evaluar(m, val))
    print("Guardado: %s" % a.out)


def cmd_sintetico(a):
    from . import sintetico
    v = sintetico.generar(a.ruta, a.min, a.semilla)
    print("Sesion sintetica de %d min: %s (verdad en %s_verdad.json; Yang %s, Holter %s)" % (
        a.min, a.ruta, os.path.splitext(a.ruta)[0], v["yang"], {k: round(x, 1) for k, x in v["holter"].items()}))


def main(argv=None):
    ap = argparse.ArgumentParser(prog="python -m offline", description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ganancia-ecg", type=float, default=datos.GANANCIA_AD8232)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("analizar", help="informe completo de una sesion")
    p.add_argument("bin")
    p.add_argument("--out", required=True)
    p.add_argument("--calidad", help="modelo de calidad entrenado (.joblib)")
    p.add_argument("--cnn", help="modelo de la CNN entrenado (.pt)")
    p.set_defaults(f=cmd_analizar)
    p = sub.add_parser("etiquetar-calidad", help="ventanas para etiquetar B/A/I")
    p.add_argument("bin")
    p.add_argument("--out", required=True)
    p.add_argument("--n", type=int, default=200)
    p.add_argument("--calidad")
    p.set_defaults(f=cmd_etiquetar_calidad)
    p = sub.add_parser("etiquetar-picos", help="ondas R candidatas para revisar")
    p.add_argument("bin")
    p.add_argument("--out", required=True)
    p.set_defaults(f=cmd_etiquetar_picos)
    p = sub.add_parser("entrenar-calidad", help="Isolation Forest + T1/T2 con etiquetas")
    p.add_argument("bins", nargs="+")
    p.add_argument("--etiquetas", nargs="*")
    p.add_argument("--out", required=True)
    p.set_defaults(f=cmd_entrenar_calidad)
    p = sub.add_parser("entrenar-cnn", help="entrena la CNN con R revisadas")
    p.add_argument("--par", nargs=2, action="append", metavar=("BIN", "PICOS_CSV"))
    p.add_argument("--npz", action="append", help=".npz con ecg, fs y picos (otra fuente de datos)")
    p.add_argument("--validacion", nargs=2, action="append", metavar=("BIN", "PICOS_CSV"))
    p.add_argument("--calidad-csv", help="calidad.csv etiquetado: las ventanas I se ignoran")
    p.add_argument("--epocas", type=int, default=50)
    p.add_argument("--lote", type=int, default=64)
    p.add_argument("--aumento", type=int, default=1, help="copias ruidosas por ventana limpia")
    p.add_argument("--out", required=True)
    p.set_defaults(f=cmd_entrenar_cnn)
    p = sub.add_parser("sintetico", help="genera una sesion sintetica de produccion")
    p.add_argument("ruta")
    p.add_argument("--min", type=int, default=20)
    p.add_argument("--semilla", type=int, default=0)
    p.set_defaults(f=cmd_sintetico)
    a = ap.parse_args(argv)
    a.f(a)


if __name__ == "__main__":
    main()
