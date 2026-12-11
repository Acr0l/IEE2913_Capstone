"""cnn.py - Deteccion de ondas R con la CNN 1D de Zahid et al. (IEEE TBME 69(1), 2022), offline (I1, OFF-3).

Lo que se toma del articulo:
    - encoder de 6 capas convolucionales (kernels 9, 9, 6, 6, 3, 3; filtros 16, 16, 32, 32, 64, 64), cada una con
      batch-norm, ReLU y max-pooling x2; dropout al final del encoder; decoder de 6 convoluciones transpuestas que lo
      espeja; capa final de 1x1 que da la probabilidad de "R" por muestra (mapa de segmentacion 1D);
    - etiqueta: un pulso de 5 muestras centrado en cada R;
    - entrada normalizada linealmente a [-1, +1] por ventana;
    - entrenamiento: entropia cruzada binaria, Adam (lr 1e-3), 50 epocas, lotes de 64, pesos iniciales uniformes en
      [-0,1, 0,1] (unico agregado: el sesgo de la capa de salida parte en la proporcion de muestras R, ver _red);
    - aumento de datos: deriva de linea base, artefactos de movimiento, ruido gaussiano y senoidales;
    - verificacion: si dos R caen a menos de 300 ms, se compara una ventana centrada en cada candidata con los latidos
      de referencia anterior y siguiente (prob > 0,5); el puntaje es el producto de las dos correlaciones de Pearson y
      se elimina la candidata de menor puntaje.
Lo que se adapta al Holter:
    - 250 Hz (el articulo usa 400 Hz). La ventana de la verificacion (60 muestras a 400 Hz = 150 ms) queda en 38
      muestras; el pulso de la etiqueta se mantiene en 5 muestras (20 ms);
    - el articulo no detalla el decoder: aqui cada etapa es una convolucion transpuesta de kernel 2 y paso 2, lo que
      da ~48 mil parametros frente a los 38 209 del articulo (mismo orden de magnitud);
    - ventana de 20,48 s (5120 muestras): el articulo usa 20 s y la red necesita un largo multiplo de 2^6;
    - la entrada es la senal ya filtrada 0,5-40 Hz (ecg.filtrar), la misma que el resto del offline.
La red NO viene entrenada: el articulo no publica pesos. Se entrena con datos del equipo (entrenar()), cuyas
etiquetas se preparan con etiquetas.py. PyTorch es opcional: sin el, el offline usa Pan-Tompkins.
"""
import json
import os

import numpy as np

from .datos import FS

VENTANA = 5120
ANCHO_PULSO = 5
VERIF_DIST_S = 0.300
VERIF_VENT = int(round(0.150 * FS))     # 38 muestras
UMBRAL = 0.5
KERNELS = (9, 9, 6, 6, 3, 3)
FILTROS = (16, 16, 32, 32, 64, 64)


def hay_torch():
    try:
        import torch  # noqa: F401
        return True
    except ImportError:
        return False


def _red():
    import warnings
    import torch
    warnings.filterwarnings("ignore", message="Using padding='same' with even kernel")
    from torch import nn

    class Zahid1D(nn.Module):
        def __init__(self):
            super().__init__()
            enc, c_in = [], 1
            for k, f in zip(KERNELS, FILTROS):
                enc += [nn.Conv1d(c_in, f, k, padding="same"), nn.BatchNorm1d(f), nn.ReLU(), nn.MaxPool1d(2)]
                c_in = f
            enc.append(nn.Dropout(0.2))
            self.encoder = nn.Sequential(*enc)
            dec = []
            for f in FILTROS[::-1][1:] + (16,):
                dec += [nn.ConvTranspose1d(c_in, f, 2, stride=2), nn.BatchNorm1d(f), nn.ReLU()]
                c_in = f
            self.decoder = nn.Sequential(*dec)
            self.salida = nn.Conv1d(c_in, 1, 1)
            for m in self.modules():
                if isinstance(m, (nn.Conv1d, nn.ConvTranspose1d)):
                    nn.init.uniform_(m.weight, -0.1, 0.1)
                    nn.init.zeros_(m.bias)
            # sesgo de salida = log(p / (1 - p)) con p = fraccion de muestras "R" (~5 de cada ~200 a 75 lpm): la red
            # parte prediciendo la proporcion real en vez de 0,5 y no gasta las primeras epocas en aprenderla
            p = ANCHO_PULSO * 75.0 / 60.0 / FS
            nn.init.constant_(self.salida.bias, float(np.log(p / (1 - p))))

        def forward(self, x):                      # x: (lote, 1, VENTANA) -> logits (lote, 1, VENTANA)
            return self.salida(self.decoder(self.encoder(x)))

    torch.set_num_threads(max(1, os.cpu_count() or 1))
    return Zahid1D()


def n_parametros():
    return sum(p.numel() for p in _red().parameters() if p.requires_grad)


# ------------------------------------------------------------------------------------------------ datos
def normalizar(x):
    x = np.nan_to_num(np.asarray(x, np.float32))
    lo, hi = float(np.min(x)), float(np.max(x))
    return np.zeros_like(x) if hi - lo < 1e-12 else (2.0 * (x - lo) / (hi - lo) - 1.0).astype(np.float32)


def mascara(r, n, ancho=ANCHO_PULSO):
    y = np.zeros(n, np.float32)
    h = ancho // 2
    for i in r:
        y[max(0, i - h):min(n, i + h + 1)] = 1.0
    return y


def aumentar(x, rng):
    """Una version ruidosa de x (mV filtrados): deriva, movimiento, ruido gaussiano y senoidales, al azar."""
    n = len(x)
    t = np.arange(n) / FS
    amp = float(np.percentile(np.abs(x), 99)) or 1.0
    y = x.copy()
    if rng.random() < 0.6:   # deriva de linea base (respiracion, movimiento lento)
        y += amp * rng.uniform(0.1, 1.0) * np.sin(2 * np.pi * rng.uniform(0.05, 0.5) * t + rng.uniform(0, 6.3))
    if rng.random() < 0.5:   # artefactos de movimiento: escalones con caida exponencial
        for _ in range(rng.integers(1, 6)):
            i = rng.integers(0, n)
            y[i:] += amp * rng.uniform(-1.5, 1.5) * np.exp(-(np.arange(n - i)) / (FS * rng.uniform(0.05, 0.6)))
    if rng.random() < 0.7:   # ruido gaussiano (muscular)
        y += amp * rng.uniform(0.02, 0.4) * rng.standard_normal(n)
    if rng.random() < 0.3:   # senoidales (red y armonicos, o una interferencia)
        y += amp * rng.uniform(0.05, 0.5) * np.sin(2 * np.pi * rng.choice([50.0, 100.0, rng.uniform(1, 40)]) * t)
    return y.astype(np.float32)


class Registro:
    """Un registro de entrenamiento: senal filtrada a 250 Hz, R verdaderas y mascara de muestras a ignorar."""

    def __init__(self, x, r, ignorar=None, nombre=""):
        self.x = np.asarray(x, np.float32)
        self.r = np.asarray(r, int)
        self.ignorar = np.zeros(len(x), bool) if ignorar is None else np.asarray(ignorar, bool)
        self.nombre = nombre

    def ventanas_utiles(self, paso):
        """Inicios de ventanas completas sin muestras a ignorar."""
        cum = np.r_[0, np.cumsum(self.ignorar | np.isnan(self.x))]
        return [a for a in range(0, len(self.x) - VENTANA + 1, paso) if cum[a + VENTANA] - cum[a] == 0]


def desde_npz(ruta):
    """.npz con ecg (mV, cualquier fs), fs y picos (indices en esa fs). Se remuestrea a 250 Hz y se filtra."""
    from scipy.signal import resample_poly
    from math import gcd
    from .ecg import filtrar
    d = np.load(ruta)
    fs = int(d["fs"])
    x = np.asarray(d["ecg"], float)
    r = np.asarray(d["picos"], float)
    if fs != FS:
        g = gcd(FS, fs)
        x = resample_poly(x, FS // g, fs // g)
        r = r * FS / fs
    return Registro(filtrar(x), np.round(r).astype(int), nombre=os.path.basename(ruta))


def ejemplos(registros, paso=VENTANA // 2, aumento=1, semilla=0):
    """(X, Y) para entrenar: cada ventana util limpia y `aumento` copias ruidosas."""
    rng = np.random.default_rng(semilla)
    X, Y = [], []
    for reg in registros:
        for a in reg.ventanas_utiles(paso):
            x = reg.x[a:a + VENTANA]
            r = reg.r[(reg.r >= a) & (reg.r < a + VENTANA)] - a
            y = mascara(r, VENTANA)
            X.append(normalizar(x))
            Y.append(y)
            for _ in range(aumento):
                X.append(normalizar(aumentar(x, rng)))
                Y.append(y)
    if not X:
        raise ValueError("ninguna ventana util de %.1f s en los registros de entrenamiento" % (VENTANA / FS))
    return np.stack(X)[:, None, :], np.stack(Y)[:, None, :]


# ------------------------------------------------------------------------------------------------ entrenamiento
def entrenar(reg_entrenamiento, reg_validacion=None, epocas=50, lote=64, lr=1e-3, aumento=1, semilla=0,
             registro=print):
    import torch
    from torch import nn
    torch.manual_seed(semilla)
    red = _red()
    X, Y = ejemplos(reg_entrenamiento, aumento=aumento, semilla=semilla)
    Xt, Yt = torch.from_numpy(X), torch.from_numpy(Y)
    opt = torch.optim.Adam(red.parameters(), lr=lr)
    perdida = nn.BCEWithLogitsLoss()
    historia = []
    for ep in range(epocas):
        red.train()
        perm = torch.randperm(len(Xt))
        tot = 0.0
        for k in range(0, len(perm), lote):
            idx = perm[k:k + lote]
            opt.zero_grad()
            loss = perdida(red(Xt[idx]), Yt[idx])
            loss.backward()
            opt.step()
            tot += float(loss) * len(idx)
        fila = dict(epoca=ep + 1, perdida=tot / len(Xt))
        if reg_validacion and ((ep + 1) % 5 == 0 or ep + 1 == epocas):
            fila.update(evaluar(Modelo(red), reg_validacion))
        historia.append(fila)
        registro("epoca %3d  perdida %.4f%s" % (ep + 1, fila["perdida"],
                 ("  F1 %.4f  sens %.4f  VPP %.4f" % (fila["f1"], fila["sens"], fila["vpp"])) if "f1" in fila else ""))
    return Modelo(red, dict(epocas=epocas, lote=lote, lr=lr, aumento=aumento, n_ventanas=int(len(X)),
                            historia=historia))


# ------------------------------------------------------------------------------------------------ inferencia
class Modelo:
    def __init__(self, red, meta=None):
        self.red = red
        self.meta = meta or {}

    def guardar(self, ruta):
        import torch
        torch.save({"estado": self.red.state_dict(), "fs": FS, "ventana": VENTANA, "ancho": ANCHO_PULSO,
                    "meta": self.meta}, ruta)

    @staticmethod
    def cargar(ruta):
        import torch
        d = torch.load(ruta, map_location="cpu", weights_only=False)
        if d.get("fs") != FS or d.get("ventana") != VENTANA:
            raise ValueError("%s: el modelo es para fs=%s y ventana=%s" % (ruta, d.get("fs"), d.get("ventana")))
        red = _red()
        red.load_state_dict(d["estado"])
        return Modelo(red, d.get("meta"))

    def probabilidad(self, xf, ignorar=None, paso=VENTANA * 3 // 4, lote=32):
        """Probabilidad de R por muestra para una senal larga (ventanas traslapadas; en el traslape, el maximo)."""
        import torch
        n = len(xf)
        p = np.zeros(n, np.float32)
        if n < VENTANA:
            xf = np.r_[np.nan_to_num(xf), np.zeros(VENTANA - n)]
        inicios = list(range(0, max(1, len(xf) - VENTANA + 1), paso))
        if inicios[-1] + VENTANA < len(xf):
            inicios.append(len(xf) - VENTANA)
        self.red.eval()
        with torch.no_grad():
            for k in range(0, len(inicios), lote):
                bloque = inicios[k:k + lote]
                X = np.stack([normalizar(xf[a:a + VENTANA]) for a in bloque])[:, None, :]
                out = torch.sigmoid(self.red(torch.from_numpy(X))).numpy()[:, 0, :]
                for a, o in zip(bloque, out):
                    m = min(VENTANA, n - a)
                    if m > 0:
                        p[a:a + m] = np.maximum(p[a:a + m], o[:m])
        if ignorar is not None:
            p[np.asarray(ignorar, bool)] = 0.0
        return p

    def detectar(self, xf, ignorar=None, verificar_=True):
        p = self.probabilidad(xf, ignorar)
        r = picos_de_mapa(p, xf)
        return (verificar(r, p, xf) if verificar_ else r), p


def picos_de_mapa(p, xf, umbral=UMBRAL):
    """Una R por region contigua sobre el umbral: el extremo de la senal (polaridad dominante) en la region +-40 ms."""
    m = p > umbral
    edges = np.flatnonzero(np.diff(np.r_[0, m.astype(np.int8), 0]))
    x = np.nan_to_num(xf)
    if len(edges) == 0:
        return np.zeros(0, int)
    centros = [(a + b - 1) // 2 for a, b in zip(edges[0::2], edges[1::2])]
    pol = np.sign(np.median(x[centros])) or 1.0
    h = int(0.04 * FS)
    r = [max(0, c - h) + int(np.argmax(pol * x[max(0, c - h):c + h + 1])) for c in centros]
    return np.unique(np.array(r, int))


def verificar(r, p, xf):
    """Verificacion de Zahid et al.: pares a menos de 300 ms, se elimina el de menor parecido con sus vecinos."""
    r = list(np.asarray(r, int))
    x = np.nan_to_num(xf)
    h = VERIF_VENT // 2
    seg = lambda i: x[i - h:i + h] if i - h >= 0 and i + h <= len(x) else None

    def corr(a, b):
        sa, sb = seg(a), seg(b)
        if sa is None or sb is None or np.std(sa) == 0 or np.std(sb) == 0:
            return 0.0
        return float(np.corrcoef(sa, sb)[0, 1])

    cambio = True
    while cambio:
        cambio = False
        for k in range(len(r) - 1):
            if r[k + 1] - r[k] < VERIF_DIST_S * FS:
                prev = next((r[j] for j in range(k - 1, -1, -1) if p[r[j]] > UMBRAL), None)
                nxt = next((r[j] for j in range(k + 2, len(r)) if p[r[j]] > UMBRAL), None)
                pts = []
                for c in (r[k], r[k + 1]):
                    s = 1.0
                    for ref in (prev, nxt):
                        s *= corr(c, ref) if ref is not None else 1.0
                    pts.append(s)
                del r[k + (0 if pts[0] < pts[1] else 1)]
                cambio = True
                break
    return np.array(r, int)


def evaluar(modelo, registros, tol_s=0.075):
    """Sensibilidad, VPP y F1 sobre registros con R conocidas (tolerancia de 75 ms, la habitual en la literatura)."""
    from .ecg import concordancia
    tp = fn = fp = 0
    for reg in registros:
        r, _ = modelo.detectar(reg.x, reg.ignorar)
        verd = reg.r[~reg.ignorar[np.clip(reg.r, 0, len(reg.x) - 1)]]
        a, b, c = concordancia(verd, r, tol_s)
        tp, fn, fp = tp + a, fn + b, fp + c
    sens = tp / (tp + fn) if tp + fn else float("nan")
    vpp = tp / (tp + fp) if tp + fp else float("nan")
    f1 = 2 * tp / (2 * tp + fn + fp) if tp else 0.0
    return dict(sens=sens, vpp=vpp, f1=f1, vp=tp, fn=fn, fp=fp)


def meta_json(modelo):
    return json.dumps({k: v for k, v in modelo.meta.items() if k != "historia"}, ensure_ascii=False)
