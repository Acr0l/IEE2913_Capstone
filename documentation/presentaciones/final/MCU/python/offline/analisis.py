"""analisis.py - Procesamiento offline completo de una sesion (OFF-1 a OFF-6), sin graficos.

    ECG:  filtro 0,5-40 Hz (5.o orden, fase cero) -> ventanas de 10 s -> calidad (reglas + Isolation Forest) ->
          deteccion de R (CNN si hay modelo entrenado; si no, Pan-Tompkins) solo en ventanas buenas/aceptables ->
          RR, FC instantanea y resumen; concordancia con los latidos que marco el Holter.
    Presion: cada ciclo con el metodo de Yang (presion_yang.py), con el resultado del Holter al lado.
"""
import warnings

import numpy as np

from . import calidad, ecg, presion_yang
from .datos import FS


def procesar_ecg(ses, modelo_calidad=None, modelo_cnn=None, avisos=None):
    avisos = avisos if avisos is not None else []
    xf = ecg.filtrar(ses.ecg_mv)
    inval = ses.invalido
    r_pt = ecg.detectar_pan_tompkins(xf, inval)
    vs, X, info = calidad.tabla(ses, xf, r_pt)
    if modelo_calidad is None:
        modelo_calidad = calidad.ModeloCalidad()
        try:
            modelo_calidad.entrenar(X)
            avisos.append("Calidad: Isolation Forest entrenado con esta misma sesion y umbrales T1/T2 PROVISORIOS "
                          "(sin calibrar con ventanas etiquetadas). Ver etiquetar/entrenar-calidad.")
        except ValueError as e:
            modelo_calidad = None
            avisos.append("Calidad: %s; se usan solo las reglas duras." % e)
    elif not modelo_calidad.calibrado:
        avisos.append("Calidad: el modelo cargado no tiene T1/T2 calibrados con etiquetas.")
    if modelo_calidad is not None:
        grado, punt, motivo = calidad.clasificar(modelo_calidad, X, info)
    else:
        punt = np.full(len(vs), np.nan)
        motivo = [calidad.regla_dura(i) or "" for i in info]
        grado = np.array([2 if m else 1 for m in motivo], int)
    utilizable = np.zeros(ses.n, bool)
    for (a, b), g in zip(vs, grado):
        if g < 2:
            utilizable[a:b] = True
    utilizable &= ~inval
    if modelo_cnn is not None:
        r, prob = modelo_cnn.detectar(xf, ignorar=~utilizable)
        detector = "CNN 1D (Zahid et al.)"
    else:
        r, prob = r_pt, None
        detector = "Pan-Tompkins (CNN sin entrenar)"
    r = r[utilizable[r]] if len(r) else r
    t_fc, rr, fc = ecg.rr_y_fc(r, utilizable)
    resumen = ecg.resumen_fc(t_fc, fc)
    holter = np.flatnonzero(ses.latido_holter)
    holter_u = holter[utilizable[holter]] if len(holter) else holter
    vp, solo_off, solo_holter = ecg.concordancia(r, holter_u)
    vp_pt, _, _ = ecg.concordancia(r, r_pt[utilizable[r_pt]] if len(r_pt) else r_pt)
    seg = lambda g: float(np.sum(grado == g)) * calidad.VENTANA_S
    resumen.update(
        detector=detector, latidos=int(len(r)),
        s_bueno=seg(0), s_aceptable=seg(1), s_inaceptable=seg(2),
        s_registro=float(np.sum(~np.isnan(ses.ecg_codigo)) / FS), s_sesion=ses.duracion_s,
        s_suelto=float(np.sum(ses.suelto) / FS), s_sin_dato=float(np.sum(np.isnan(ses.ecg_codigo)) / FS),
        s_saturado=float(np.sum(ses.saturado) / FS),
        holter_latidos=int(len(holter_u)), concord_holter=vp, solo_offline=solo_off, solo_holter=solo_holter,
        concord_pt=vp_pt,
        calidad_calibrada=bool(modelo_calidad is not None and modelo_calidad.calibrado),
        calidad_t1=None if modelo_calidad is None else modelo_calidad.t1,
        calidad_t2=None if modelo_calidad is None else modelo_calidad.t2)
    filas = []
    for k, ((a, b), g) in enumerate(zip(vs, grado)):
        rv = r[(r >= a) & (r < b)]
        fcv = fc[(t_fc * FS >= a) & (t_fc * FS < b)]
        fila = dict(ventana=k, inicio_s=a / FS, hora=ses.hora(a / FS), grado=calidad.GRADOS[g],
                    puntaje=float(punt[k]), motivo=motivo[k], latidos=int(len(rv)),
                    fc_mediana=float(np.median(fcv)) if len(fcv) else np.nan,
                    invalido_s=info[k]["invalido_s"])
        fila.update({c: float(X[k, j]) for j, c in enumerate(calidad.CARACTERISTICAS)})
        filas.append(fila)
    return dict(xf=xf, r=r, r_pt=r_pt, prob=prob, holter=holter, ventanas=vs, grado=grado, puntaje=punt,
                filas_ventanas=filas, t_fc=t_fc, rr=rr, fc=fc, utilizable=utilizable, resumen=resumen,
                modelo_calidad=modelo_calidad)


def procesar_presion(ses):
    filas, series = [], []
    for c in ses.ciclos:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", np.exceptions.RankWarning if hasattr(np, "exceptions") else Warning)
            fila, ser = presion_yang.analizar(c)
        fila["hora"] = ses.hora(c.t0)
        filas.append(fila)
        series.append(ser)
    return filas, series


def procesar(ses, modelo_calidad=None, modelo_cnn=None):
    avisos = []
    if ses.tramas_danadas:
        avisos.append("%d tramas con CRC o sincronia invalidos (descartadas)." % ses.tramas_danadas)
    if ses.cierre is None:
        avisos.append("Sin trama de cierre: copia del navegador o sesion cortada por un reinicio.")
    e = procesar_ecg(ses, modelo_calidad, modelo_cnn, avisos)
    pf, ps = procesar_presion(ses)
    return dict(ecg=e, presion=pf, presion_series=ps, avisos=avisos)
