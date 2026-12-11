"""calidad.py - Calidad del ECG por ventana: indices de calidad (SQI) + Isolation Forest (I1, OFF-3 y OFF-4).

Metodo (Xu et al., JMIR mHealth uHealth 2021, SensEcho):
    - ventanas de 10 s;
    - un vector de caracteristicas de tiempo y frecuencia por ventana (el articulo usa 8; no publica la lista
      completa, solo curtosis, asimetria, distancia entre latidos adyacentes y potencias espectrales). Aqui se usan
      las 8 de CARACTERISTICAS, con la misma familia;
    - Isolation Forest no supervisado (2000 arboles, 5 % de anomalias, como el articulo) entrenado con ventanas SIN
      etiquetar;
    - dos umbrales sobre el puntaje (T1 > T2) separan bueno / aceptable / inaceptable. Se fijan con un conjunto
      PEQUENO de ventanas etiquetadas por personas (calibrar()). Sin calibracion se usan umbrales provisorios por
      cuantil y el informe lo advierte.
Reglas duras (Xu et al., Tabla 1: perdida de senal > 2 s es inaceptable), antes del modelo:
    - mas de 2 s sin dato, con electrodo suelto o saturado dentro de la ventana -> inaceptable;
    - menos de 2 latidos detectados -> inaceptable.
Las inaceptables no se usan para la FC (OFF-4).

Puntaje: score_samples de scikit-learn (mas alto = mas normal).
"""
import json

import numpy as np
from scipy import signal, stats

from .datos import FS

_trapz = getattr(np, "trapezoid", None) or np.trapz   # numpy < 2.0

VENTANA_S = 10.0
N_ARBOLES = 2000
CONTAMINACION = 0.05
MAX_INVALIDO_S = 2.0
GRADOS = ("bueno", "aceptable", "inaceptable")
CARACTERISTICAS = (
    "curtosis",          # kSQI: un ECG limpio es muy picudo (curtosis alta); el ruido gaussiano ~3
    "asimetria",         # sSQI
    "p_qrs",             # pSQI: potencia 5-15 Hz / 5-40 Hz (energia del QRS)
    "p_base",            # basSQI: 1 - potencia 0-1 Hz / 0-40 Hz (deriva de linea base), sobre el crudo
    "p_alta",            # potencia > 40 Hz / total, sobre el crudo (ruido muscular, red)
    "acuerdo_det",       # bSQI: F1 entre dos detectores a +-150 ms
    "corr_latidos",      # mediana de la correlacion de cada latido con la plantilla de la ventana (forma estable)
    "cv_rr",             # coeficiente de variacion de los RR
)


def ventanas(n, ventana_s=VENTANA_S):
    w = int(ventana_s * FS)
    return [(a, a + w) for a in range(0, n - w + 1, w)]


def _potencia(x, f_lo, f_hi, f, pxx):
    m = (f >= f_lo) & (f < f_hi)
    return float(_trapz(pxx[m], f[m])) if m.any() else 0.0


def _det_simple(xf):
    """Segundo detector, independiente de Pan-Tompkins: picos de |derivada| con umbral relativo."""
    d = np.abs(np.diff(xf, prepend=xf[0]))
    if not np.any(d > 0):
        return np.zeros(0, int)
    pk, _ = signal.find_peaks(d, height=0.35 * np.percentile(d, 99.5), distance=int(0.25 * FS))
    return pk


def _f1(a, b, tol):
    if len(a) == 0 and len(b) == 0:
        return 1.0
    if len(a) == 0 or len(b) == 0:
        return 0.0
    tp = sum(1 for v in a if np.min(np.abs(b - v)) <= tol)
    return 2.0 * tp / (len(a) + len(b))


def caracteristicas(crudo_mv, filtrado_mv, invalido, r, a, b):
    """Vector de CARACTERISTICAS de la ventana [a, b) y la cantidad de muestras no utilizables."""
    inv = int(np.sum(invalido[a:b]))
    x = filtrado_mv[a:b]
    raw = crudo_mv[a:b]
    if np.isnan(x).mean() > 0.5:
        return np.full(len(CARACTERISTICAS), np.nan), inv, 0
    x = np.nan_to_num(x - np.nanmean(x))
    raw = np.nan_to_num(raw - np.nanmean(raw))
    rr = r[(r >= a) & (r < b)]
    f, pxx = signal.welch(raw, fs=FS, nperseg=min(len(raw), 2 * FS))
    ff, pxf = signal.welch(x, fs=FS, nperseg=min(len(x), 2 * FS))
    tot_raw = _potencia(raw, 0, FS / 2, f, pxx) or 1e-12
    p40 = _potencia(raw, 0, 40, f, pxx) or 1e-12
    p540 = _potencia(x, 5, 40, ff, pxf) or 1e-12
    v = dict(
        curtosis=float(stats.kurtosis(x, fisher=False)) if np.std(x) > 0 else 0.0,
        asimetria=float(stats.skew(x)) if np.std(x) > 0 else 0.0,
        p_qrs=_potencia(x, 5, 15, ff, pxf) / p540,
        p_base=1.0 - _potencia(raw, 0, 1, f, pxx) / p40,
        p_alta=_potencia(raw, 40, FS / 2, f, pxx) / tot_raw,
        acuerdo_det=_f1(rr - a, _det_simple(x), int(0.15 * FS)),
        corr_latidos=_corr_plantilla(x, rr - a),
        cv_rr=float(np.std(np.diff(rr)) / np.mean(np.diff(rr))) if len(rr) >= 3 else 1.0,
    )
    return np.array([v[k] for k in CARACTERISTICAS]), inv, len(rr)


def _corr_plantilla(x, r, pre=0.2, post=0.4):
    lo, hi = int(pre * FS), int(post * FS)
    segs = [x[i - lo:i + hi] for i in r if i - lo >= 0 and i + hi <= len(x)]
    if len(segs) < 3:
        return 0.0
    S = np.array(segs)
    t = np.median(S, axis=0)
    if np.std(t) == 0:
        return 0.0
    c = [np.corrcoef(s, t)[0, 1] if np.std(s) > 0 else 0.0 for s in S]
    return float(np.median(c))


def tabla(sesion, filtrado, r, ventana_s=VENTANA_S):
    """Matriz de caracteristicas de toda la sesion: (lista de ventanas, X, info por ventana)."""
    crudo = sesion.ecg_mv
    inv = sesion.invalido
    vs, X, info = [], [], []
    for a, b in ventanas(sesion.n, ventana_s):
        v, n_inv, n_lat = caracteristicas(crudo, filtrado, inv, r, a, b)
        vs.append((a, b))
        X.append(v)
        info.append(dict(invalido_s=n_inv / FS, latidos=n_lat, suelto_s=float(np.sum(sesion.suelto[a:b])) / FS))
    return vs, np.array(X) if X else np.zeros((0, len(CARACTERISTICAS))), info


def regla_dura(info):
    """Motivo si la ventana es inaceptable sin mirar el modelo, o None."""
    if info["invalido_s"] > MAX_INVALIDO_S:
        return "electrodo suelto" if info["suelto_s"] > MAX_INVALIDO_S else "sin dato o saturada"
    if info["latidos"] < 2:
        return "menos de 2 latidos"
    return None


class ModeloCalidad:
    """Isolation Forest + escalado + umbrales T1/T2. Se guarda y se carga como .joblib."""

    def __init__(self, t1=None, t2=None, calibrado=False):
        self.bosque = None
        self.media = None
        self.desv = None
        self.t1, self.t2, self.calibrado = t1, t2, calibrado
        self.n_entrenamiento = 0
        self.metricas = {}

    def _z(self, X):
        return (X - self.media) / self.desv

    def entrenar(self, X, semilla=0):
        from sklearn.ensemble import IsolationForest
        X = X[np.all(np.isfinite(X), axis=1)]
        if len(X) < 20:
            raise ValueError("muy pocas ventanas para entrenar el Isolation Forest (%d)" % len(X))
        self.media = X.mean(axis=0)
        self.desv = X.std(axis=0) + 1e-9
        self.bosque = IsolationForest(n_estimators=N_ARBOLES, contamination=CONTAMINACION, random_state=semilla,
                                      n_jobs=-1).fit(self._z(X))
        s = self.bosque.score_samples(self._z(X))
        # provisorios: T2 = el corte del 5 % de anomalias del modelo; T1 = cuantil 25 % de los puntajes
        self.t2 = float(self.bosque.offset_)
        self.t1 = float(max(np.percentile(s, 25), self.t2 + 1e-6))
        self.calibrado = False
        self.n_entrenamiento = len(X)
        return self

    def puntaje(self, X):
        out = np.full(len(X), np.nan)
        ok = np.all(np.isfinite(X), axis=1)
        if ok.any():
            out[ok] = self.bosque.score_samples(self._z(X[ok]))
        return out

    def grado(self, puntajes):
        g = np.where(puntajes >= self.t1, 0, np.where(puntajes >= self.t2, 1, 2))
        g[~np.isfinite(puntajes)] = 2
        return g

    def calibrar(self, puntajes, etiquetas):
        """Elige T1 > T2 que maximizan la exactitud balanceada sobre ventanas etiquetadas (0 bueno, 1 aceptable,
        2 inaceptable), como Xu et al. con su conjunto de validacion."""
        p = np.asarray(puntajes, float)
        y = np.asarray(etiquetas, int)
        ok = np.isfinite(p)
        p, y = p[ok], y[ok]
        if len(p) < 10 or len(np.unique(y)) < 2:
            raise ValueError("se necesitan al menos 10 ventanas etiquetadas con 2 grados distintos")
        cand = np.unique(np.percentile(p, np.linspace(0, 100, 101)))
        best = (-1.0, None, None)
        for i, t2 in enumerate(cand):
            for t1 in cand[i:]:
                pred = np.where(p >= t1, 0, np.where(p >= t2, 1, 2))
                bal = np.mean([np.mean(pred[y == k] == k) for k in np.unique(y)])
                if bal > best[0]:
                    best = (bal, float(t1), float(t2))
        self.t1, self.t2 = best[1], best[2]
        self.calibrado = True
        pred = self.grado(p)
        self.metricas = dict(exactitud=float(np.mean(pred == y)), exactitud_balanceada=float(best[0]),
                             n_etiquetadas=int(len(y)),
                             confusion=[[int(np.sum((y == i) & (pred == j))) for j in range(3)] for i in range(3)])
        return self.metricas

    def guardar(self, ruta):
        import joblib
        joblib.dump(self, ruta)

    @staticmethod
    def cargar(ruta):
        import joblib
        return joblib.load(ruta)

    def describir(self):
        return json.dumps(dict(t1=self.t1, t2=self.t2, calibrado=self.calibrado, n_entrenamiento=self.n_entrenamiento,
                               metricas=self.metricas), ensure_ascii=False)


def clasificar(modelo, X, info):
    """(grado 0/1/2 por ventana, puntaje, motivo)."""
    punt = modelo.puntaje(X)
    g = modelo.grado(punt)
    motivo = ["" for _ in info]
    for k, inf in enumerate(info):
        m = regla_dura(inf)
        if m:
            g[k] = 2
            motivo[k] = m
        elif g[k] == 2:
            motivo[k] = "anomalia (Isolation Forest)"
    return g, punt, motivo


def leer_etiquetas_por_archivo(rutas):
    """{archivo: {inicio_s: grado}} de varios CSV de calidad. Filas sin `archivo` valen para cualquier sesion ("")."""
    import csv
    mapa = {"b": 0, "bueno": 0, "a": 1, "aceptable": 1, "i": 2, "inaceptable": 2, "1": 0, "2": 1, "3": 2}
    out = {}
    for ruta in rutas:
        with open(ruta, newline="", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                e = (row.get("etiqueta") or "").strip().lower()
                if e in mapa:
                    out.setdefault((row.get("archivo") or "").strip(), {})[round(float(row["inicio_s"]), 3)] = mapa[e]
    return out


def leer_etiquetas(ruta):
    """CSV con columnas inicio_s y etiqueta (B/A/I o bueno/aceptable/inaceptable). Filas sin etiqueta se ignoran."""
    import csv
    mapa = {"b": 0, "bueno": 0, "a": 1, "aceptable": 1, "i": 2, "inaceptable": 2, "1": 0, "2": 1, "3": 2}
    out = {}
    with open(ruta, newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            e = (row.get("etiqueta") or "").strip().lower()
            if e in mapa:
                out[round(float(row["inicio_s"]), 3)] = mapa[e]
    return out
