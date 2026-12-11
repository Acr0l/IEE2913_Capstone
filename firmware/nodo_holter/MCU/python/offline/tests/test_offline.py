"""Pruebas del offline con una sesion sintetica de verdad conocida. Desde MCU/python:  python -m pytest offline -q"""
import json
import os
import subprocess
import sys

import numpy as np
import pytest
from scipy import signal

from offline import analisis, calidad, cnn, datos, ecg, etiquetas, informe, presion_yang, sintetico
from offline.datos import FS

PY = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


@pytest.fixture(scope="module")
def sesion(tmp_path_factory):
    d = tmp_path_factory.mktemp("ses")
    ruta = str(d / "S.BIN")
    verdad = sintetico.generar(ruta, n_min=20, semilla=3)
    return ruta, datos.cargar(ruta), verdad


@pytest.fixture(scope="module")
def resultado(sesion):
    _, ses, _ = sesion
    return analisis.procesar(ses)


def test_lectura(sesion):
    _, ses, v = sesion
    assert ses.n == 20 * 60 * FS
    assert ses.tramas_danadas == 0
    assert len(ses.ciclos) == 3
    assert abs(np.sum(ses.suelto) / FS - 30) < 1
    assert abs(np.sum(np.isnan(ses.ecg_codigo)) / FS - 5) < 1
    c = ses.ciclos[0]
    assert abs(np.mean(c.mmhg[:datos.ZERO_N])) < 0.1          # el cero del ciclo deja la manga en 0 mmHg
    assert c.holter["resultado"] == "valido" and abs(c.holter["pas"] - v["holter"]["pas"]) < 0.1
    assert ses.ciclos[2].holter["resultado"] == "abortado"


def test_filtro_respuesta():
    n = 60 * FS
    t = np.arange(n) / FS

    def gan(f):
        y = ecg.filtrar(np.sin(2 * np.pi * f * t))
        s = slice(10 * FS, n - 10 * FS)
        return 20 * np.log10(np.std(y[s]) / np.std(np.sin(2 * np.pi * f * t[s])))
    assert abs(gan(10)) < 0.1
    assert -7 < gan(0.5) < -5          # -3 dB del diseno, duplicado por la ida y vuelta
    assert -7 < gan(40) < -5
    assert gan(50) < -20 and gan(100) < -60


def test_pan_tompkins(sesion):
    _, ses, v = sesion
    xf = ecg.filtrar(ses.ecg_mv)
    r = ecg.detectar_pan_tompkins(xf, ses.invalido)
    rt = np.array(v["r"])
    limpio = rt[rt < 5 * 60 * FS]
    vp, fn, fp = ecg.concordancia(limpio, r[r < 5 * 60 * FS], 0.05)
    assert fn <= 2 and fp <= 2


def test_rr_atipicos():
    r = np.cumsum(np.full(60, FS))           # 60 lpm
    r = np.sort(np.r_[r, r[30] + FS // 3])   # un latido falso
    t, rr, fc = ecg.rr_y_fc(r, np.ones(r[-1] + 2, bool))
    assert np.all(np.abs(fc - 60) < 1)


def test_calidad(sesion, resultado):
    _, ses, _ = sesion
    e = resultado["ecg"]
    g = e["grado"]
    k_suelto = [k for k, (a, b) in enumerate(e["ventanas"]) if np.mean(ses.suelto[a:b]) > 0.5]
    assert k_suelto and all(g[k] == 2 for k in k_suelto)
    limpias = [e["puntaje"][k] for k, (a, b) in enumerate(e["ventanas"]) if b <= 4 * 60 * FS]
    ruido = [e["puntaje"][k] for k, (a, b) in enumerate(e["ventanas"]) if 5 * 60 * FS <= a and b <= 9 * 60 * FS]
    assert np.median(limpias) > np.median(ruido)


def test_calibracion():
    rng = np.random.default_rng(0)
    p = np.r_[rng.normal(0, 0.05, 100), rng.normal(-0.3, 0.05, 40), rng.normal(-0.6, 0.05, 40)]
    y = np.r_[np.zeros(100), np.ones(40), np.full(40, 2)].astype(int)
    m = calidad.ModeloCalidad()
    met = m.calibrar(p, y)
    assert met["exactitud_balanceada"] > 0.95
    assert -0.3 < m.t1 < 0 and -0.6 < m.t2 < -0.3


def test_yang_sobre_envolvente_exacta():
    """Sin filtro ni ruido, sobre la envolvente analitica: error propio del ajuste de 6.o orden. Con esta envolvente
    asimetrica la PAM queda +2,3 mmHg y los cruces +-1,1 mmHg (el polinomio suaviza el quiebre del maximo)."""
    P = np.linspace(170, 40, 70)
    R = sintetico.envolvente(P)
    mu, sd = P.mean(), P.std()
    c = np.polyfit((P - mu) / sd, R, presion_yang.GRADO)
    Pg = np.linspace(P.min(), P.max(), 4000)
    Rg = np.polyval(c, (Pg - mu) / sd)
    k = int(np.argmax(Rg))
    Rg = Rg / Rg[k]
    assert abs(Pg[k] - sintetico.ENV["pam"]) < 3.0
    assert abs(presion_yang._cruce(Pg, Rg, k, +1, 0.5) - sintetico.ENV["pas"]) < 1.5
    assert abs(presion_yang._cruce(Pg, Rg, k, -1, 0.7) - sintetico.ENV["pad"]) < 1.5


def test_yang_ciclos(resultado):
    filas = resultado["presion"]
    for f in filas[:2]:
        assert f["motivo"] == ""
        assert abs(f["pas"] - sintetico.ENV["pas"]) < 5
        assert abs(f["pam"] - sintetico.ENV["pam"]) < 5
        assert abs(f["pad"] - sintetico.ENV["pad"]) < 5
        assert abs(f["tasa_mmhg_s"] - 3.0) < 0.2
    assert filas[2]["motivo"] and np.isnan(filas[2]["pas"])


def test_informe(sesion, resultado, tmp_path):
    _, ses, _ = sesion
    r = informe.escribir(ses, resultado, str(tmp_path))
    for f in ("informe.html", "resumen.json", "ventanas.csv", "latidos.csv", "presion.csv"):
        assert os.path.getsize(tmp_path / f) > 0
    assert len(os.listdir(tmp_path / "figuras")) == 3 + 3
    assert r["ecg"]["latidos"] > 1000
    json.load(open(tmp_path / "resumen.json"))


def test_etiquetas(sesion, tmp_path):
    _, ses, _ = sesion
    ruta, hojas, n = etiquetas.picos_csv(ses, str(tmp_path))
    ok, pend = etiquetas.leer_picos(ruta)
    assert len(ok) > 1000 and len(pend) == n
    reg = etiquetas.registro_desde_bin(ses, ruta)
    assert reg.ignorar.sum() >= np.sum(ses.invalido)
    ruta_c, hojas_c = etiquetas.calidad_csv(ses, str(tmp_path), n=30)
    assert len(open(ruta_c).read().splitlines()) == 31 and len(hojas_c) == 3


def test_traductor(sesion, tmp_path):
    ruta, _, _ = sesion
    out = tmp_path / "s.csv"
    subprocess.run([sys.executable, os.path.join(PY, "traductor_bin.py"), ruta, "--formato", "csv", "--out", str(out)],
                   check=True, capture_output=True)
    import csv
    filas = list(csv.DictReader(open(out)))
    prs = [f for f in filas if f["tipo"] == "PRESION"]
    assert {f["ciclo"] for f in prs} == {"1", "2", "3"}
    assert abs(float(prs[0]["mmhg_min"])) < 1.5           # el auto-cero del ciclo queda en ~0 mmHg
    ev = [f for f in filas if f.get("evento") == "NIBP"]
    assert len(ev) == 2


@pytest.mark.skipif(not cnn.hay_torch(), reason="sin PyTorch")
def test_cnn_forma_y_verificacion():
    import torch
    red = cnn._red()
    assert red(torch.zeros(2, 1, cnn.VENTANA)).shape == (2, 1, cnn.VENTANA)
    y = cnn.mascara([10, 100], 200)
    assert y.sum() == 2 * cnn.ANCHO_PULSO
    # verificacion: R falsa a 100 ms de una verdadera (en un pico de ruido) -> se elimina la falsa
    n = 20 * FS
    x = np.zeros(n)
    rr = np.arange(FS, n - FS, FS)
    for i in rr:
        x[i - 3:i + 4] += np.hanning(7)
    falsa = rr[5] + 25
    x[falsa] += 0.4
    r = np.sort(np.r_[rr, falsa])
    p = np.full(n, 0.9)
    v = cnn.verificar(r, p, x)
    assert falsa not in v and len(v) == len(rr)


@pytest.mark.skipif(not cnn.hay_torch(), reason="sin PyTorch")
def test_cnn_aprende(sesion):
    """Entrenamiento corto sobre la sesion sintetica: debe superar F1 0,95 en la misma senal (prueba de humo)."""
    _, ses, v = sesion
    xf = ecg.filtrar(ses.ecg_mv)
    rt = np.array(v["r"])
    reg = cnn.Registro(xf, rt, ses.invalido)
    m = cnn.entrenar([reg], epocas=12, aumento=3, registro=lambda *_: None)
    assert cnn.evaluar(m, [reg])["f1"] > 0.95
