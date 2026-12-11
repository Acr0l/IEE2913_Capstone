"""presion_yang.py - Presion arterial offline por ciclo: metodo oscilometrico con ajuste polinomial (I1, OFF-2/OFF-5).

Metodo:
    1. Oscilaciones: la presion de manga (ruta DC, 50 Hz, en mmHg con el cero del ciclo) se filtra con un Butterworth
       pasa-banda de 1.er orden de 0,5 a 5 Hz, en ida y vuelta (Lim et al., Sensors 2015): quita la componente lenta
       del desinflado y deja las oscilaciones sin desfase. 5 Hz = 300 lpm.
    2. Pulsos (Yang et al., BioMed Res. Int. 2017): cada pulso va de pie a pie; su amplitud A_i es pico menos pie y
       P_i es la presion de manga (componente lenta) en el pico. Solo se usan los pulsos del desinflado controlado.
       Dos picos deben distar al menos 0,6 periodos del pulso (autocorrelacion del ciclo), para no contar la onda
       dicrota como otro pulso.
       Yang revisaba los pies a mano; aqui se reemplaza por una regla automatica: se descarta un pulso cuya amplitud
       supere 1,6 veces la mediana de sus 4 vecinos (artefacto), y se informa cuantos se descartaron.
    3. R_i = A_i / A_max. Ajuste de un polinomio de 6.o orden R(P) por minimos cuadrados.
    4. Con la curva ajustada (renormalizada a maximo 1): PAM = presion del maximo; PAS = cruce de 0,5 del lado de mayor
       presion; PAD = cruce de 0,7 del lado de menor presion (Yang: 0,5 / 0,7 / 1,0).
    5. Tambien sin ajuste, como en Yang: PAM = pulso maximo; PAS = primer pulso con R >= 0,5; PAD = ultimo con R >= 0,7.
Son los niveles PROPIOS de este metodo; el Holter usa los suyos (0,70 / 0,65, Angyal et al.) y aqui solo se informa su
resultado al lado, sin mezclar los metodos. Advertencias del articulo: los niveles son arbitrarios (cercanos a las
medianas publicadas, 0,48 y 0,71) y el ajuste no redujo la variabilidad de la PAD. Error propio del ajuste: con una
envolvente asimetrica sin ruido (tests/test_offline.py) el polinomio desplaza la PAM unos +2 mmHg y los cruces ~1 mmHg,
porque suaviza el quiebre del maximo.
"""
import numpy as np
from scipy import signal

from .datos import PRS_FS

NIVEL_PAS, NIVEL_PAD = 0.5, 0.7
GRADO = 6
_OSC = signal.butter(1, (0.5, 5.0), btype="bandpass", fs=PRS_FS, output="sos")
_LENTA = signal.butter(2, 0.5, btype="low", fs=PRS_FS, output="sos")
FC_MAX_LPM = 180.0
RECHAZO_FACTOR = 1.6
MIN_PULSOS = 10
MIN_POR_LADO = 3
FIN_DESINFLADO_MMHG = 20.0
VACIADO_MMHG_S = 10.0


def _uniforme(t, y):
    tu = np.arange(t[0], t[-1] + 1e-9, 1.0 / PRS_FS)
    return tu, np.interp(tu, t, y)


def ventana_desinflado(p_lenta):
    """(i0, i1): desde que la manga empieza a bajar tras el maximo hasta el vaciado o FIN_DESINFLADO_MMHG."""
    i_max = int(np.argmax(p_lenta))
    if p_lenta[i_max] < 60:
        return None
    baja = np.flatnonzero(p_lenta[i_max:] <= p_lenta[i_max] - 3.0)
    if len(baja) == 0:
        return None
    i0 = i_max + int(baja[0])
    tasa = -np.gradient(p_lenta) * PRS_FS
    fin = [len(p_lenta) - 1]
    f1 = np.flatnonzero(p_lenta[i0:] <= FIN_DESINFLADO_MMHG)
    if len(f1):
        fin.append(i0 + int(f1[0]))
    f2 = np.flatnonzero(tasa[i0:] > VACIADO_MMHG_S)
    if len(f2):
        fin.append(i0 + int(f2[0]))
    i1 = min(fin)
    return (i0, i1) if i1 - i0 > 5 * PRS_FS else None


def periodo(seg):
    """Periodo dominante del pulso (muestras) por autocorrelacion entre 30 y 180 lpm. La distancia minima entre
    picos es 0,6 periodos: asi la onda dicrota (que llega ~0,3 s despues del pico sistolico) no cuenta como pulso."""
    x = seg - np.mean(seg)
    ac = np.correlate(x, x, mode="full")[len(x) - 1:]
    lo, hi = int(60.0 / FC_MAX_LPM * PRS_FS), min(len(ac) - 1, int(2.0 * PRS_FS))
    if hi <= lo:
        return lo
    return lo + int(np.argmax(ac[lo:hi + 1]))


def pulsos(osc, p_lenta, i0, i1):
    """Pulsos dentro de [i0, i1]: (picos, pies, amplitud, presion, descartados)."""
    seg = osc[i0:i1 + 1]
    dist = max(int(60.0 / FC_MAX_LPM * PRS_FS), int(0.6 * periodo(seg)))
    ref = float(np.percentile(np.abs(seg), 99)) or 1.0
    pk, _ = signal.find_peaks(seg, distance=dist, prominence=0.05 * ref)
    picos, pies = [], []
    for k, i in enumerate(pk):
        a = pk[k - 1] if k else max(0, i - dist * 3)
        j = a + int(np.argmin(seg[a:i + 1]))
        if j < i:
            picos.append(i0 + int(i))
            pies.append(i0 + int(j))
    picos, pies = np.array(picos, int), np.array(pies, int)
    amp = osc[picos] - osc[pies] if len(picos) else np.zeros(0)
    pres = p_lenta[picos] if len(picos) else np.zeros(0)
    ok = np.ones(len(amp), bool)
    for k in range(len(amp)):
        vec = np.r_[amp[max(0, k - 2):k], amp[k + 1:k + 3]]
        if len(vec) >= 2 and amp[k] > RECHAZO_FACTOR * np.median(vec):
            ok[k] = False
    return picos[ok], pies[ok], amp[ok], pres[ok], int(np.sum(~ok))


def _cruce(P, R, desde, hacia, nivel):
    """Primer cruce de R por debajo de `nivel` caminando por la grilla desde el indice `desde` en direccion `hacia`."""
    paso = 1 if hacia > 0 else -1
    k = desde
    while 0 <= k + paso < len(P):
        if R[k + paso] <= nivel < R[k]:
            f = (R[k] - nivel) / (R[k] - R[k + paso])
            return float(P[k] + f * (P[k + paso] - P[k]))
        k += paso
    return np.nan


def analizar(ciclo):
    """Resultado del ciclo (dict) y series para graficar."""
    r = dict(ciclo=ciclo.n, t0_s=ciclo.t0, pas=np.nan, pam=np.nan, pad=np.nan, pas_sin_ajuste=np.nan,
             pam_sin_ajuste=np.nan, pad_sin_ajuste=np.nan, pulsos=0, descartados=0, p_max=np.nan, tasa_mmhg_s=np.nan,
             r2_ajuste=np.nan, motivo="",
             holter_resultado=ciclo.holter.get("resultado"), holter_pas=ciclo.holter.get("pas"),
             holter_pam=ciclo.holter.get("pam"), holter_pad=ciclo.holter.get("pad"),
             holter_motivo=ciclo.holter.get("motivo"))
    ser = dict(t=None, p=None, osc=None, ventana=None, picos=None, pies=None, P=None, R=None, curva=None)
    if len(ciclo.t) < 10 * PRS_FS:
        r["motivo"] = "ciclo muy corto"
        return r, ser
    t, p = _uniforme(ciclo.t, ciclo.mmhg)
    osc = signal.sosfiltfilt(_OSC, p)
    lenta = signal.sosfiltfilt(_LENTA, p)
    ser.update(t=t, p=p, osc=osc)
    r["p_max"] = float(np.max(lenta))
    w = ventana_desinflado(lenta)
    if w is None:
        r["motivo"] = "sin desinflado medible"
        return r, ser
    i0, i1 = w
    ser["ventana"] = (i0, i1)
    r["tasa_mmhg_s"] = float(-np.polyfit(t[i0:i1 + 1] - t[i0], lenta[i0:i1 + 1], 1)[0])
    pk, pies, A, P, desc = pulsos(osc, lenta, i0, i1)
    r.update(pulsos=int(len(pk)), descartados=desc)
    ser.update(picos=pk, pies=pies)
    if len(pk) < MIN_PULSOS:
        r["motivo"] = "pocos pulsos (%d)" % len(pk)
        return r, ser
    R = A / np.max(A)
    ser.update(P=P, R=R)
    k_max = int(np.argmax(A))
    # sin ajuste (los pulsos van en orden de tiempo = presion decreciente)
    r["pam_sin_ajuste"] = float(P[k_max])
    sob = np.flatnonzero(R[:k_max + 1] >= NIVEL_PAS)
    bajo = np.flatnonzero(R[k_max:] >= NIVEL_PAD)
    r["pas_sin_ajuste"] = float(P[sob[0]]) if len(sob) else np.nan
    r["pad_sin_ajuste"] = float(P[k_max + bajo[-1]]) if len(bajo) else np.nan
    if k_max < MIN_POR_LADO or len(A) - 1 - k_max < MIN_POR_LADO:
        r["motivo"] = "maximo en el borde del desinflado"
        return r, ser
    # ajuste polinomial de 6.o orden (x centrado y escalado para que el ajuste este bien condicionado)
    mu, sd = float(np.mean(P)), float(np.std(P)) or 1.0
    c = np.polyfit((P - mu) / sd, R, GRADO)
    pred = np.polyval(c, (P - mu) / sd)
    r["r2_ajuste"] = float(1 - np.sum((R - pred) ** 2) / np.sum((R - np.mean(R)) ** 2))
    Pg = np.linspace(P.min(), P.max(), 2000)
    Rg = np.polyval(c, (Pg - mu) / sd)
    k = int(np.argmax(Rg))
    Rg = Rg / Rg[k]
    ser["curva"] = (Pg, Rg)
    if k in (0, len(Pg) - 1):
        r["motivo"] = "el maximo de la curva cae en el borde"
        return r, ser
    r["pam"] = float(Pg[k])
    r["pas"] = _cruce(Pg, Rg, k, +1, NIVEL_PAS)
    r["pad"] = _cruce(Pg, Rg, k, -1, NIVEL_PAD)
    if np.isnan(r["pas"]):
        r["motivo"] = "la curva no cruza 0,5 sobre la PAM (inflado insuficiente)"
    elif np.isnan(r["pad"]):
        r["motivo"] = "la curva no cruza 0,7 bajo la PAM (desinflado corto)"
    elif not (r["pad"] < r["pam"] < r["pas"]):
        r["motivo"] = "orden PAD < PAM < PAS no se cumple"
    return r, ser
