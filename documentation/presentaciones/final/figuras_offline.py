"""Figuras de las láminas del procesamiento offline: SVG en línea, para que hereden la tipografía de la lámina.

Son ilustraciones con señales sintéticas, no mediciones del equipo. El ECG y el ciclo de presión salen del mismo
modelo que MCU/python/offline/sintetico.py y se procesan como en MCU/python/offline: pasa-banda de 0,5 a 40 Hz de
fase cero (ecg.py) y método de Yang para la presión (presion_yang.py). Necesita numpy y scipy.
"""
import numpy as np
from scipy import signal

FS, PRS_FS = 250, 50
INK, MUTED, RULE, SURFACE, ACCENT, BG = "#F5F5F7", "#86868B", "#424245", "#1D1D1F", "#2997FF", "#000000"
W = 752                                  # una columna de .split: (1920 - 2 * 160 - 96) / 2
_BANDA = signal.butter(5, (0.5, 40.0), btype="bandpass", fs=FS, output="sos")      # ecg.py
_OSC = signal.butter(1, (0.5, 5.0), btype="bandpass", fs=PRS_FS, output="sos")     # presion_yang.py
_LENTA = signal.butter(2, 0.5, btype="low", fs=PRS_FS, output="sos")
ENV = dict(pam=95.0, pas=125.0, pad=78.0)                                          # sintetico.py
_SH = (ENV["pas"] - ENV["pam"]) / np.sqrt(np.log(2.0))
_SL = (ENV["pam"] - ENV["pad"]) / np.sqrt(np.log(1 / 0.7))


# ============================================================ piezas de SVG
def _svg(h, alt, piezas):
    return ('<svg width="%d" height="%d" viewBox="0 0 %d %d" role="img" aria-label="%s" style="display:block">%s</svg>'
            % (W, h, W, h, alt, "".join(piezas)))


def _texto(x, y, s, color=MUTED, size=26, anchor="start", peso=400):
    return ('<text x="%.1f" y="%.1f" fill="%s" font-size="%d" font-weight="%d" text-anchor="%s">%s</text>'
            % (x, y, color, size, peso, anchor, s))


def _linea(x0, y0, x1, y1, color=RULE, ancho=1):
    return ('<line x1="%.1f" y1="%.1f" x2="%.1f" y2="%.1f" stroke="%s" stroke-width="%s" stroke-linecap="round"/>'
            % (x0, y0, x1, y1, color, ancho))


def _punto(x, y, r, color):
    """Marcador con anillo del color de fondo, para que se lea encima del trazo."""
    return '<circle cx="%.1f" cy="%.1f" r="%s" fill="%s" stroke="%s" stroke-width="3"/>' % (x, y, r, color, BG)


def _trazo(xs, ys, color=INK, ancho=3):
    """Polilínea; un NaN corta el trazo (un hueco se ve como hueco)."""
    tramos, actual = [], []
    for x, y in zip(xs, ys):
        if np.isfinite(y):
            actual.append("%.1f,%.1f" % (x, y))
        elif actual:
            tramos.append(actual)
            actual = []
    if actual:
        tramos.append(actual)
    return "".join('<polyline points="%s" fill="none" stroke="%s" stroke-width="%s" stroke-linejoin="round" '
                   'stroke-linecap="round"/>' % (" ".join(t), color, ancho) for t in tramos)


def _y(v, lo, hi, top, alto):
    """Valor -> coordenada y dentro de [top, top + alto]; arriba es mayor."""
    return top + alto - (np.asarray(v, float) - lo) / (hi - lo) * alto


def _llave(x0, x1, y, alto=10):
    """Corchete horizontal que marca un intervalo."""
    return _linea(x0, y - alto, x0, y, MUTED, 2) + _linea(x0, y, x1, y, MUTED, 2) + _linea(x1, y - alto, x1, y, MUTED, 2)


# ============================================================ señales
def _latido(t):
    g = lambda mu, sd, a: a * np.exp(-0.5 * ((t - mu) / sd) ** 2)
    return g(-0.16, 0.025, 40) + g(-0.025, 0.008, -60) + g(0.0, 0.010, 450) + g(0.025, 0.008, -90) + g(0.22, 0.045, 110)


def _ecg(n, r):
    """ECG limpio de n muestras con las R en los índices r (la forma P-QRS-T de sintetico.py, en µV)."""
    x = np.zeros(n)
    pre = int(0.3 * FS)
    forma = _latido(np.arange(-pre, int(0.5 * FS)) / FS)
    for i in r:
        a, b = max(0, i - pre), min(n, i - pre + len(forma))
        x[a:b] += forma[a - (i - pre):b - (i - pre)]
    return x


def _erres(n, rr_s, rng, var=0.03):
    r, pos = [], 0.4 * FS
    while pos < n - 0.5 * FS:
        r.append(int(round(pos)))
        pos += rr_s * FS * (1 + var * rng.uniform(-1, 1))
    return np.array(r, int)


def filtrar(x):
    """El filtro de ecg.filtrar sobre un tramo sin huecos."""
    return signal.sosfiltfilt(_BANDA, x - np.mean(x))


def _envolvente(P):
    P = np.asarray(P, float)
    return np.where(P >= ENV["pam"], np.exp(-((P - ENV["pam"]) / _SH) ** 2), np.exp(-((ENV["pam"] - P) / _SL) ** 2))


def _ciclo(rng, p_top=170.0, hr=72.0):
    """Presión de manga de un ciclo a 50 Hz, como sintetico.ciclo_presion: auto-cero, inflado, retención, desinflado
    a 3 mmHg/s con pulsos (y onda dícrota) y vaciado."""
    tt = np.arange(0, 80, 1.0 / PRS_FS)
    base = p_top - np.where(tt < 3, 3.0 * tt ** 2 / 6.0, 3.0 * (tt - 1.5))
    base = base[:np.argmax(base < 35.0) + 1]
    fase = (tt[:len(base)] * hr / 60.0) % 1.0
    onda = np.exp(-((fase - 0.15) / 0.07) ** 2) + 0.35 * np.exp(-((fase - 0.45) / 0.08) ** 2)
    onda = (onda - onda.min()) / (onda.max() - onda.min())
    p = np.concatenate([np.zeros(PRS_FS), np.linspace(0, p_top, int(p_top / 15.0 * PRS_FS)),
                        np.full(3 * PRS_FS, p_top), base + 1.6 * _envolvente(base) * onda,
                        np.maximum(base[-1] - 60.0 * np.arange(1, 3 * PRS_FS) / PRS_FS, 0)])
    return p + 0.17 * rng.standard_normal(len(p))


def _cruce(P, R, desde, paso, nivel):
    k = desde
    while 0 <= k + paso < len(P):
        if R[k + paso] <= nivel < R[k]:
            return float(P[k] + (R[k] - nivel) / (R[k] - R[k + paso]) * (P[k + paso] - P[k]))
        k += paso
    return np.nan


def _yang(p):
    """presion_yang.analizar sin sus salidas de error: oscilaciones, ventana de desinflado, pulsos de pie a pie,
    polinomio de 6.o orden y PAM / PAS / PAD en el máximo, 0,5 y 0,7."""
    osc, lenta = signal.sosfiltfilt(_OSC, p), signal.sosfiltfilt(_LENTA, p)
    i_max = int(np.argmax(lenta))
    i0 = i_max + int(np.flatnonzero(lenta[i_max:] <= lenta[i_max] - 3.0)[0])
    tasa = -np.gradient(lenta) * PRS_FS
    fin = [len(p) - 1]
    for cond in (lenta[i0:] <= 20.0, tasa[i0:] > 10.0):
        k = np.flatnonzero(cond)
        if len(k):
            fin.append(i0 + int(k[0]))
    i1 = min(fin)
    seg = osc[i0:i1 + 1]
    x = seg - np.mean(seg)
    ac = np.correlate(x, x, mode="full")[len(x) - 1:]
    lo, hi = int(60.0 / 180.0 * PRS_FS), int(2.0 * PRS_FS)
    dist = max(lo, int(0.6 * (lo + int(np.argmax(ac[lo:hi + 1])))))
    pk, _ = signal.find_peaks(seg, distance=dist, prominence=0.05 * np.percentile(np.abs(seg), 99))
    picos, pies = [], []
    for k, i in enumerate(pk):
        a = pk[k - 1] if k else max(0, i - dist * 3)
        j = a + int(np.argmin(seg[a:i + 1]))
        if j < i:
            picos.append(i)
            pies.append(j)
    picos, pies = np.array(picos), np.array(pies)
    A, P = seg[picos] - seg[pies], lenta[i0 + picos]
    ok = np.ones(len(A), bool)
    for k in range(len(A)):
        vec = np.r_[A[max(0, k - 2):k], A[k + 1:k + 3]]
        ok[k] = not (len(vec) >= 2 and A[k] > 1.6 * np.median(vec))
    A, P = A[ok], P[ok]
    R = A / np.max(A)
    mu, sd = float(np.mean(P)), float(np.std(P))
    coef = np.polyfit((P - mu) / sd, R, 6)
    Pg = np.linspace(P.min(), P.max(), 2000)
    Rg = np.polyval(coef, (Pg - mu) / sd)
    k = int(np.argmax(Rg))
    Rg = Rg / Rg[k]
    return dict(osc=osc, i0=i0, i1=i1, P=P, R=R, Pg=Pg, Rg=Rg, pam=float(Pg[k]),
                pas=_cruce(Pg, Rg, k, +1, 0.5), pad=_cruce(Pg, Rg, k, -1, 0.7))


# ============================================================ figuras (una por paso)
def fig_leer():
    """Tramas de la tarjeta -> señal continua; la trama que no pasa la verificación deja un hueco."""
    rng = np.random.default_rng(1)
    n_tramas, mala, sep = 8, 5, 12
    n = int(6.4 * FS)
    x = (_ecg(n + FS, _erres(n + FS, 0.83, rng)) + 6 * rng.standard_normal(n + FS))[:n]   # con latidos hasta el borde
    lo, hi = x.min(), x.max()
    xs = np.arange(n) / (n - 1) * W
    ancho = (W - (n_tramas - 1) * sep) / n_tramas
    top, alto = 48, 96
    c = [_texto(0, 26, "Tramas en la tarjeta")]
    for k in range(n_tramas):
        x0 = k * (ancho + sep)
        if k == mala:
            c.append('<rect x="%.1f" y="%d" width="%.1f" height="%d" rx="10" fill="none" stroke="%s" stroke-width="2"/>'
                     % (x0 + 1, top + 1, ancho - 2, alto - 2, ACCENT))
            c.append(_linea(x0 + 26, top + 28, x0 + ancho - 26, top + alto - 28, ACCENT, 2))
            c.append(_linea(x0 + 26, top + alto - 28, x0 + ancho - 26, top + 28, ACCENT, 2))
            c.append(_texto(x0 + ancho / 2, top + alto + 40, "falla la verificación", anchor="middle", size=24))
            hueco = (xs >= x0) & (xs <= x0 + ancho)
        else:
            c.append('<rect x="%.1f" y="%d" width="%.1f" height="%d" rx="10" fill="%s"/>' % (x0, top, ancho, alto, SURFACE))
            m = (xs >= x0 + 10) & (xs <= x0 + ancho - 10)
            c.append(_trazo(xs[m], _y(x[m], lo, hi, top + 16, alto - 32), MUTED, 2))
    top2, alto2 = 290, 150
    c.append(_texto(0, top2 - 24, "Señal en una grilla de 250 Hz"))
    c.append(_trazo(xs, _y(np.where(hueco, np.nan, x), lo, hi, top2, alto2)))
    g0, g1 = xs[hueco][0], xs[hueco][-1]
    yb = top2 + alto2 + 28
    c.append(_llave(g0, g1, yb))
    c.append(_texto((g0 + g1) / 2, yb + 36, "hueco: no se rellena", anchor="middle", size=24))
    return _svg(yb + 46, "Ocho tramas; una falla la verificación y deja un hueco en la señal reconstruida", c)


def fig_filtrar():
    """El mismo tramo, crudo y filtrado (5 s del centro de 20 s, lejos de los bordes del filtro)."""
    rng = np.random.default_rng(2)
    n = 20 * FS
    t = np.arange(n) / FS
    crudo = (_ecg(n, _erres(n, 0.86, rng)) + 260 * np.sin(2 * np.pi * 0.28 * t) + 140 * np.sin(2 * np.pi * 0.09 * t + 1)
             + 45 * np.sin(2 * np.pi * 50 * t) + 15 * rng.standard_normal(n))
    a, b = 8 * FS, 13 * FS
    xs = np.arange(b - a) / (b - a - 1) * W
    c = []
    for top, nombre, s, color, ancho in ((0, "Crudo", crudo[a:b], MUTED, 2),
                                         (300, "Filtrado", filtrar(crudo)[a:b], INK, 3)):
        c.append(_texto(0, top + 26, nombre))
        c.append(_trazo(xs, _y(s, s.min(), s.max(), top + 48, 210), color, ancho))
    seg_px = W / 5.0
    c.append(_linea(W - seg_px, 600, W, 600, MUTED, 2))
    c.append(_texto(W - seg_px - 14, 608, "1 s", anchor="end", size=24))
    return _svg(620, "El mismo tramo de electrocardiograma, crudo arriba y filtrado abajo", c)


def fig_calidad():
    """Una ventana de 10 s de cada grado."""
    rng = np.random.default_rng(3)
    n = 30 * FS
    t = np.arange(n) / FS
    limpio = _ecg(n, _erres(n, 0.8, rng))
    a, b = 10 * FS, 20 * FS
    buena = filtrar(limpio + 6 * rng.standard_normal(n))[a:b]
    aceptable = filtrar(limpio + 70 * rng.standard_normal(n) + 250 * np.sin(2 * np.pi * 0.3 * t))[a:b]
    mala = filtrar(limpio + 25 * rng.standard_normal(n))[a:b]
    riel = 2.4 * mala.max()
    mala[int(3.4 * FS):] = riel                                   # electrodo suelto: la salida se va al riel
    xs = np.arange(b - a) / (b - a - 1) * W
    c = []
    for k, (nombre, nota, s, color, hi) in enumerate((("Buena", "se usa", buena, INK, buena.max()),
                                                      ("Aceptable", "se usa", aceptable, INK, aceptable.max()),
                                                      ("Inaceptable", "se descarta: electrodo suelto", mala, ACCENT, riel))):
        top = k * 214
        c.append(_texto(0, top + 28, nombre, INK, 28, peso=500))
        c.append(_texto(W, top + 28, nota, anchor="end", size=24))
        c.append(_trazo(xs, _y(s, s.min(), hi, top + 48, 130), color, 2.5))
    return _svg(2 * 214 + 182, "Una ventana de 10 s buena, una aceptable y una inaceptable por electrodo suelto", c)


def fig_latidos():
    """Latidos detectados con el intervalo entre dos de ellos, y la frecuencia latido a latido con su filtro."""
    rng = np.random.default_rng(4)
    rr = [205, 198, 200, 203, 196, 201, 200, 199, 202, 200, 198, 204, 201, 197, 203]
    r = 100 + np.r_[0, np.cumsum(rr)]
    n = 15 * FS
    x = filtrar(_ecg(n, r) + 8 * rng.standard_normal(n))
    a, b = 4 * FS, 9 * FS
    seg = x[a:b]
    xs = np.arange(b - a) / (b - a - 1) * W
    picos = [p - 10 + int(np.argmax(seg[p - 10:p + 11])) for p in r - a if 10 <= p < b - a - 10]
    top, alto = 116, 180
    ys = _y(seg, seg.min(), seg.max(), top, alto)
    c = [_texto(0, 26, "Latidos detectados"), _trazo(xs, ys)]
    p1, p2 = picos[1], picos[2]
    rr_s = (p2 - p1) / FS
    c.append(_llave(xs[p1], xs[p2], 96))
    c.append(_texto((xs[p1] + xs[p2]) / 2, 74, ("%.2f s" % rr_s).replace(".", ","), INK, 26, "middle"))
    c += [_punto(xs[p], ys[p], 8, ACCENT) for p in picos]
    c.append(_texto(0, 350, ("60 / %.2f s = %.0f latidos por minuto" % (rr_s, 60 / rr_s)).replace(".", ","), INK, 30,
                    peso=500))
    # frecuencia latido a latido: un latido perdido duplica el intervalo y sale del filtro de ecg.rr_atipicos
    m, perdido = 40, 14
    fc = 75 + 4 * np.sin(2 * np.pi * np.arange(m) / 22) + rng.normal(0, 1.0, m)
    fc[perdido] /= 2
    rr_m = 60 / fc
    ref = np.array([np.median(rr_m[max(0, k - 4):k + 5]) for k in range(m)])
    fuera = np.abs(rr_m - ref) > 0.3 * ref
    top, alto, lo, hi, x0 = 452, 170, 0, 120, 52
    px = x0 + np.arange(m) / (m - 1) * (W - x0 - 8)
    c.append(_texto(0, 418, "Frecuencia latido a latido"))
    for v in (0, 50, 100):
        yy = _y(v, lo, hi, top, alto)
        c.append(_linea(x0, yy, W, yy))
        c.append(_texto(0, yy + 8, "%d" % v, size=24))
    banda = np.r_[_y(60 / (0.7 * ref), lo, hi, top, alto), _y(60 / (1.3 * ref), lo, hi, top, alto)[::-1]]
    c.append('<polygon points="%s" fill="%s" fill-opacity="0.09"/>'
             % (" ".join("%.1f,%.1f" % q for q in zip(np.r_[px, px[::-1]], banda)), INK))
    yf = _y(fc, lo, hi, top, alto)
    c += [_punto(px[k], yf[k], 5, INK) for k in range(m) if not fuera[k]]
    for k in np.flatnonzero(fuera):
        c.append('<circle cx="%.1f" cy="%.1f" r="6" fill="%s" stroke="%s" stroke-width="2.5"/>' % (px[k], yf[k], BG, MUTED))
        c.append(_texto(px[k] + 18, yf[k] + 8, "latido perdido: queda fuera", size=24))
    c.append(_texto(0, top + alto + 44, "Banda: a menos de 30 % de la mediana de sus 9 vecinos", size=24))
    return _svg(top + alto + 56, "Electrocardiograma con los latidos marcados y la frecuencia latido a latido", c)


def fig_presion():
    """Un ciclo de presión: manga cruda, oscilaciones filtradas y envolvente con su lectura."""
    p = _ciclo(np.random.default_rng(5))
    y = _yang(p)
    n = len(p)
    xs = np.arange(n) / (n - 1) * W
    x0, x1 = xs[y["i0"]], xs[y["i1"]]
    top, alto, pmax = 44, 170, 180.0
    c = [_texto(0, 26, "Presión de manga, cruda"),
         '<rect x="%.1f" y="%d" width="%.1f" height="%d" fill="%s" fill-opacity="0.07"/>' % (x0, top, x1 - x0, alto, INK)]
    for v, txt in ((0, "0"), (150, "150 mmHg")):
        yy = _y(v, 0, pmax, top, alto)
        c += [_linea(0, yy, W, yy), _texto(W, yy - 8, txt, anchor="end", size=24)]
    c.append(_trazo(xs, _y(p, 0, pmax, top, alto), INK, 2.5))
    c.append(_texto((x0 + x1) / 2, top + alto - 14, "desinflado", anchor="middle", size=24))
    # el último 0,6 s de la ventana es la respuesta del filtro al vaciado, no una oscilación: no se dibuja
    i1 = y["i1"] - int(0.6 * PRS_FS)
    osc = np.full(n, np.nan)
    osc[y["i0"]:i1 + 1] = y["osc"][y["i0"]:i1 + 1]
    lim = np.nanmax(np.abs(osc))
    c.append(_texto(0, 262, "Oscilaciones, filtradas de 0,5 a 5 Hz"))
    c.append(_trazo(xs, _y(osc, -lim, lim, 280, 120), INK, 2))
    top, alto = 500, 160
    Pmax, Pmin = y["P"].max(), y["P"].min()
    fx = lambda P: 20 + (Pmax - np.asarray(P, float)) / (Pmax - Pmin) * (W - 40)       # mayor presión a la izquierda
    fy = lambda R: _y(R, 0, 1, top, alto)
    c.append(_texto(0, 446, "Envolvente: amplitud de cada pulso"))
    c.append(_linea(0, fy(0), W, fy(0)))
    for v, nivel in ((y["pas"], 0.5), (y["pam"], 1.0), (y["pad"], 0.7)):
        c.append(_linea(fx(v), fy(0), fx(v), fy(nivel), MUTED, 1.5))
    c += [_punto(fx(P), fy(R), 4.5, INK) for P, R in zip(y["P"], y["R"])]
    c.append(_trazo(fx(y["Pg"]), fy(y["Rg"]), ACCENT, 3))
    c.append(_texto(fx(y["pas"]) - 12, fy(0.5) - 12, "Sistólica", INK, 24, "end"))
    c.append(_texto(fx(y["pam"]), fy(1.0) - 16, "Media", INK, 24, "middle"))
    c.append(_texto(fx(y["pad"]) + 12, fy(0.7) - 12, "Diastólica", INK, 24))
    c.append(_texto(W, fy(0) + 40, "presión de manga, de mayor a menor", anchor="end", size=24))
    return _svg(fy(0) + 52, "Ciclo de presión: manga cruda, oscilaciones filtradas y envolvente ajustada", c)
