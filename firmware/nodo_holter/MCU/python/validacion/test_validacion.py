"""Pruebas del pipeline de validacion con datos de resultado CONOCIDO (PROTOCOLO_VALIDACION.md §7.4).
    python -m pytest MCU/python/validacion -q
"""
import os
import sys

import numpy as np
import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.dirname(HERE))

import ble  # noqa: E402
import ecg_snr  # noqa: E402
import holter_bin  # noqa: E402
import informe  # noqa: E402
import presion  # noqa: E402
import read_holter  # noqa: E402
import sesion  # noqa: E402
import sintetico  # noqa: E402
import sistema  # noqa: E402

FS = holter_bin.FS
GOLDEN = os.path.join(HERE, "..", "..", "..", "Nodo", "test", "fixtures")


@pytest.fixture(scope="module")
def session_dir(tmp_path_factory):
    d = str(tmp_path_factory.mktemp("sesion"))
    truth = sintetico.make_session(d)
    return d, truth


# ---------------------------------------------------------------------------------------------- .BIN
def test_bin_ida_y_vuelta(tmp_path):
    rng = np.random.default_rng(3)
    n = 250 * 12
    code = np.round(8000 + 300 * rng.standard_normal(n))
    code[700:1000] = np.nan                       # una trama entera sin dato (hueco)
    code[1260:1300] = np.nan                      # relleno dentro de una trama
    lead = np.zeros(n, bool)
    lead[2000:2100] = True
    rmark = np.zeros(n, bool)
    rmark[[100, 400, 2500]] = True
    w = holter_bin.Writer()
    w.header()
    w.ecg(code, leadoff=lead, rmark=rmark, settling_until=250)
    dc = np.arange(300) + 900.0
    ac = np.arange(300) + 5000.0
    w.pressure(15000, dc, ac)
    evs = [(3, holter_bin.EVT_TEST, holter_bin.TEST_MARKER, (840, 1, 7000)), (12, 11, 1, (1700, 785, 0)),
           (70, 12, 3, (550, 300, 1700))]
    w.events(evs)
    w.close(max_latency_ms=17)
    p = str(tmp_path / "x.BIN")
    w.save(p)

    s = holter_bin.load(p)
    assert s.bad_frames == 0
    ok = ~np.isnan(code)
    # hasta la ultima muestra con dato (la trama final esta completa)
    assert np.array_equal(np.isnan(s.ecg_code[:n]), np.isnan(code))
    assert np.array_equal(s.ecg_code[:n][ok], code[ok])
    assert np.array_equal(s.ecg_leadoff[:n], lead & ok)
    assert np.array_equal(s.ecg_rmark[:n], rmark & ok & ~lead)
    assert s.ecg_settling[:250].all() and not s.ecg_settling[250:].any()
    assert s.ecg_gaps == 2
    assert np.array_equal(s.prs_dc, dc) and np.array_equal(s.prs_ac, ac)
    assert np.array_equal(s.prs_idx, 15000 + 5 * np.arange(300))
    assert s.prs_frame_n == [120, 120, 60]
    assert [(e[0], e[1], e[2], e[3]) for e in s.events] == evs
    assert s.close["max_latency_ms"] == 17
    assert holter_bin.require_test_build(s) == (840, 1, 7000 * 16)
    # el lector de referencia ve exactamente lo mismo
    ref = read_holter.read_file(p)
    assert ref["bad"] == 0 and len(ref["events"]) == len(evs) and len(ref["prs"]) == 3
    assert read_holter.describe_event(18, 2, (840, 1, 7000)).startswith("BUILD DE PRUEBA")


def test_bin_de_produccion_se_rechaza(tmp_path):
    w = holter_bin.Writer()
    w.header()
    w.ecg(np.full(500, 8000.0))
    w.close()
    p = str(tmp_path / "prod.BIN")
    w.save(p)
    with pytest.raises(holter_bin.NotTestBuild):
        holter_bin.require_test_build(holter_bin.load(p))
    with pytest.raises(holter_bin.NotTestBuild):
        informe.run(p, str(tmp_path / "out"))


# ---------------------------------------------------------------------------------------------- ECG
def _window_case(hr, snr_db, seed):
    n = 120 * FS
    clean, r = sintetico.ecg_clean(n, hr, 0.0, seed)
    s0, s1 = 30 * FS, 60 * FS
    noise = sintetico.noise_for_snr(clean, r, n, snr_db, s0, s1, seed + 1)
    truth = sintetico.true_snr(clean, noise, r, s0, s1)
    xf = ecg_snr.bandpass(8192 + clean + noise)
    rd = ecg_snr.detect_r(xf)
    est, M, _rr, motivo = ecg_snr.window_snr(xf, rd, s0, s1, 60.0 / hr * FS)
    return truth, est, motivo, M


@pytest.mark.parametrize("hr", [60, 150])
@pytest.mark.parametrize("snr_db", [24, 18, 12, 6])
def test_snr_recupera_el_verdadero(hr, snr_db):
    truth, est, motivo, M = _window_case(hr, snr_db, seed=hr + snr_db)
    assert abs(truth - snr_db) < 0.05
    assert motivo == "", motivo
    assert abs(est - truth) <= 0.5, (est, truth, M)


@pytest.mark.parametrize("hr", [60, 150])
def test_snr_0db_o_se_declara(hr):
    truth, est, motivo, _M = _window_case(hr, 0, seed=7 + hr)
    assert motivo != "" or abs(est - truth) <= 1.0


def test_ventana_con_latidos_faltantes_no_es_computable():
    hr = 70
    n = 120 * FS
    clean, r = sintetico.ecg_clean(n, hr, 0.0, 5)
    rng = np.random.default_rng(9)
    gone = rng.random(len(r)) < 0.6
    rr = 60.0 / hr * FS
    for ri in r[gone]:                                   # el 60 % de los latidos desaparece (senal plana)
        clean[int(ri - rr / 3):int(ri + 2 * rr / 3)] = 0.0
    xf = ecg_snr.bandpass(8192 + clean + np.random.default_rng(1).standard_normal(n) * 2)
    rd = ecg_snr.detect_r(xf)
    _, _, _, motivo = ecg_snr.window_snr(xf, rd, 30 * FS, 60 * FS, rr)
    assert motivo.startswith("pocos latidos")


def test_detector_contra_latidos_verdaderos_del_fixture_golden():
    import json
    jp = os.path.join(GOLDEN, "mcu_ecg_golden.json")
    if not os.path.exists(jp):
        pytest.skip("sin el fixture del Nodo al lado")
    d = json.load(open(jp))
    raw = np.fromfile(os.path.join(GOLDEN, "mcu_ecg_golden.bin"), dtype="<u2")
    code = (raw & 0x3FFF).astype(float)
    code[raw == 0xFFFF] = np.nan
    lead = (raw != 0xFFFF) & ((raw & 0x8000) != 0)
    inv = np.isnan(code) | lead | (code <= ecg_snr.SAT_LOW) | (code >= ecg_snr.SAT_HIGH)
    r = ecg_snr.detect_r(ecg_snr.bandpass(code * 0.2197), inv)
    tr = np.array(d["true_r"])
    tol = int(0.05 * FS)
    for a, b in ((0, 30000), (45000, 60000), (120000, 150000)):     # tramos limpios del fixture
        t = tr[(tr >= a) & (tr < b)]
        t = t[~inv[t]]
        rs = r[(r >= a) & (r < b)]
        tp = sum(np.any(np.abs(rs - x) <= tol) for x in t)
        fp = sum(not np.any(np.abs(t - x) <= tol) for x in rs)
        assert tp / len(t) >= 0.99 and fp <= 0.01 * len(t), (a, b, tp, len(t), fp)


def test_snr_en_la_sesion_sintetica(session_dir):
    d, truth = session_dir
    s = holter_bin.load(os.path.join(d, "S.BIN"))
    rows, _ = ecg_snr.analyze(s)
    summ = ecg_snr.summarize(rows)
    for cond in sesion.ECG_CONDITIONS:
        assert abs(summ[cond]["median"] - truth["ecg_target"][cond]) <= 0.5, (cond, summ[cond])
        assert summ[cond]["no_comp_pct"] == 0
        # todas las ventanas entran: 10 por fase de 5 min, sin margenes ni exclusiones
        assert summ[cond]["n"] == summ[cond]["n_cand"] == 10, (cond, summ[cond])
        sp, cp = summ[cond]["sin_presion"], summ[cond]["con_presion"]
        assert sp["n"] + cp["n"] == 10 and cp["n"] >= 2, (cond, sp["n"], cp["n"])
    assert len(rows) == 30 and all(w["computable"] for w in rows)
    # la etiqueta de presion coincide con los ciclos del .BIN (P1 en reposo, P2 en ejercicio, P3 en golpes)
    nibp = sesion.nibp_intervals(s)
    for w in rows:
        assert w["presion"] == any(w["t0"] < z and w["t1"] > a for a, z in nibp)
    assert not any(w["presion"] for w in rows if w["t1"] <= 60.0)        # antes de P1 no hay presion


def test_cronograma_15_min():
    assert sesion.SESSION_S == 900
    assert [(b.name, b.t0, b.t1, b.margin) for b in sesion.BLOCKS] == [
        ("Reposo", 0, 300, 0), ("Ejercicio", 300, 600, 0), ("Golpes", 600, 900, 0)]
    # cada medicion cae dentro de su fase y, aun con el peor ciclo (~150 s), termina antes del fin de la fase
    for name, t, cond in sesion.PRESSURE_SLOTS:
        b = sesion.block_at(t)
        assert b.name == cond and t + 150 <= b.t1, (name, t, cond)
    assert [s[1] for s in sesion.PRESSURE_SLOTS] == [60, 330, 660]
    assert 3 * sesion.TEST_PERIOD_S > sesion.SESSION_S                   # el 4o slot cae fuera de la sesion
    w = sesion.ecg_windows(nibp=[])
    assert len(w) == 30 and not any(x[3] for x in w)
    assert [x[1] for x in w] == [30.0 * k for k in range(30)]


def test_estabilizacion_recorta_la_primera_ventana_sin_botarla(tmp_path):
    n = 120 * FS
    clean, _ = sintetico.ecg_clean(n, 70, 0.0, 4)
    code = 8192 + clean + np.random.default_rng(2).standard_normal(n) * 3
    w = holter_bin.Writer()
    w.header()
    w.ecg(code, settling_until=2 * FS)                   # 2 s de estabilizacion, como ECG_SETTLE_MS
    p = str(tmp_path / "st.BIN")
    w.save(p)
    s = holter_bin.load(p)
    rows, _ = ecg_snr.analyze(s, windows=[("Reposo", 0.0, 30.0, False), ("Reposo", 30.0, 60.0, False)])
    assert rows[0]["computable"] and rows[1]["computable"], rows


def test_electrodo_suelto_marca_la_ventana(tmp_path):
    n = 600 * FS
    clean, _ = sintetico.ecg_clean(n, 70, 0.0, 2)
    code = 8192 + clean + np.random.default_rng(0).standard_normal(n) * 3
    lead = np.zeros(n, bool)
    lead[200 * FS:205 * FS] = True
    w = holter_bin.Writer()
    w.header()
    w.ecg(code, leadoff=lead)
    p = str(tmp_path / "lo.BIN")
    w.save(p)
    s = holter_bin.load(p)
    rows, _ = ecg_snr.analyze(s, windows=[("Reposo", 180.0, 210.0, False), ("Reposo", 240.0, 270.0, False)])
    assert rows[0]["motivo"] == "electrodo suelto" and not rows[0]["computable"]
    assert rows[1]["computable"]


# ---------------------------------------------------------------------------------------------- Presion
def _cycle_session(tmp_path, **kw):
    idx0, dc, ac, _ = sintetico.pressure_cycle(60, **kw)
    w = holter_bin.Writer()
    w.header()
    w.pressure(idx0, dc, ac)
    p = str(tmp_path / ("c%d.BIN" % abs(hash(tuple(sorted(kw.items()))))))
    w.save(p)
    return holter_bin.load(p)


@pytest.mark.parametrize("rate", [2.7, 3.0, 3.3])
def test_presion_tasa_media(tmp_path, rate):
    s = _cycle_session(tmp_path, rate=rate, seed=int(rate * 10))
    (row, _), = presion.analyze(s)
    assert abs(row["r_mean"] - rate) <= 0.01, row
    assert abs(row["e_r"] - (rate - 3.0)) <= 0.01
    assert row["sigma_r"] < 0.06                        # rampa sin oscilacion: tasa local estable


def test_presion_oscilacion_del_lazo(tmp_path):
    amp, hz = 1.0, 0.15
    s = _cycle_session(tmp_path, rate=3.0, osc_amp=amp, osc_hz=hz, seed=4)
    (row, se), = presion.analyze(s)
    # lo esperado: la misma regresion de 2 s aplicada a la rampa ideal con esa oscilacion (sin pulso ni ruido)
    t = np.arange(0, 30, 1.0 / presion.PRS_FS)
    _, r = presion.local_rates(t, 150 - 3 * t + amp * np.sin(2 * np.pi * hz * t))
    exp = np.std(r, ddof=1)
    assert abs(row["sigma_r"] - exp) <= 0.10 * exp, (row["sigma_r"], exp)


def test_presion_ruido_de_piso(tmp_path):
    sig = 0.17
    vals = []
    for k in range(40):
        s = _cycle_session(tmp_path, rate=3.0, sigma_zero=sig, seed=100 + k)
        (row, _), = presion.analyze(s)
        vals.append(row["sigma_dc_mmhg"])
    est = float(np.sqrt(np.mean(np.square(vals))))
    # el ruido sintetico se cuantiza a codigos de 0,026 mmHg: suma ~0,026/sqrt(12) en cuadratura
    exp = np.sqrt(sig ** 2 + (0.219727 / 8.3333) ** 2 / 12)
    assert abs(est - exp) <= 0.05 * exp, (est, exp)


def test_presion_en_la_sesion_sintetica(session_dir):
    d, truth = session_dir
    cyc = presion.analyze(holter_bin.load(os.path.join(d, "S.BIN")))
    names = [(c[0]["name"], c[0]["cond"]) for c in cyc]
    assert names == [("P1", "Reposo"), ("P2", "Ejercicio"), ("P3", "Golpes")]
    for (row, _), (_, rate, _) in zip(cyc, truth["prs"]):
        assert abs(row["r_mean"] - rate) <= 0.01


# ---------------------------------------------------------------------------------------------- Sistema
def test_sistema_maximos_exactos(session_dir):
    d, truth = session_dir
    s = holter_bin.load(os.path.join(d, "S.BIN"))
    summ, _ = sistema.analyze(s, holter_bin.require_test_build(s)[2])
    assert summ["l_max_ms"] == pytest.approx(truth["sd_max_ms"], abs=0.05)
    assert summ["l_max_t"] == 500
    assert summ["ram_peak_b"] == truth["ram_peak"]
    assert summ["l_ok"] and summ["dropped_ecg"] == 0


# ---------------------------------------------------------------------------------------------- BLE
def test_ble_perdidas_y_latencias(session_dir):
    d, truth = session_dir
    res, per = ble.analyze(os.path.join(d, "nodo.log"), os.path.join(d, "nav.csv"))
    assert res["n_gen"] == truth["n_gen"]
    assert res["got_nodo"] == truth["got"] and res["got_nav"] == truth["got"]
    lost16 = np.sort(per["lost_nodo"] & 0xFFFF)
    assert np.array_equal(lost16, np.sort(truth["lost_seq"]))         # las perdidas exactas (cruzando la vuelta)
    # L1 = L - L_min (la envolvente toca el paquete mas rapido)
    assert np.max(np.abs(per["L1"] - truth["L1"])) <= 0.5
    # L2 con la sincronia por pings (incertidumbre RTT_min/2 = 1,5 ms)
    ok = np.isfinite(per["L2"])
    assert ok.sum() == truth["got"]
    assert np.max(np.abs(per["L2"][ok] - truth["L2"])) <= 2.0
    lo, hi = res["ci_e2e"]
    assert lo < res["pdr_e2e"] < hi


def test_ble_cortes_de_continuidad_no_cuentan_como_perdidas(session_dir):
    d, truth = session_dir
    res, _ = ble.analyze(os.path.join(d, "nodo.log"), n_breaks=3)
    assert res["n_gen"] == truth["n_gen"] - 3


def test_unwrap16():
    s = np.array([65533, 65534, 65535, 0, 1, 3])
    assert list(ble.unwrap16(s)) == [65533, 65534, 65535, 65536, 65537, 65539]


def test_clopper_pearson_sin_perdidas():
    lo, hi = ble.clopper_pearson(9000, 9000)
    assert hi == 1.0 and abs((1 - lo) - 3.0 / 9000) < 1e-4              # regla de tres


# ---------------------------------------------------------------------------------------------- Informe
def test_informe_completo(session_dir, tmp_path):
    d, _ = session_dir
    out = str(tmp_path / "res")
    R = informe.run(os.path.join(d, "S.BIN"), out, os.path.join(d, "nodo.log"), os.path.join(d, "nav.csv"))
    for f in ("resumen.md", "0_cronograma.png", "1_ecg_snr.png", "2_presion.png", "3_sistema.png", "4_ble.png",
              "ecg_snr.csv", "presion_ciclos.csv", "sistema.csv", "paquetes.csv"):
        assert os.path.getsize(os.path.join(out, f)) > 0, f
    md = open(os.path.join(out, "resumen.md"), encoding="utf-8").read()
    assert "ECG Reposo" in md and "entrega extremo a extremo" in md and "cumple" in md
    assert R["ble"]["n_gen"] == 4500


def test_informe_avisa_si_el_periodo_no_es_el_del_cronograma(session_dir, tmp_path):
    d, _ = session_dir
    R = informe.run(os.path.join(d, "S.BIN"), str(tmp_path / "ok"))
    assert "AVISO" not in informe.resumen_md(R)
    R["period"] = 840                                     # un .BIN del build de prueba anterior (sesion de 30 min)
    assert "AVISO" in informe.resumen_md(R)


def test_bin_de_prueba_sin_marca_se_analiza_con_aviso(tmp_path):
    """Si la marca (evento 18 code 2) no quedó grabada pero sí los eventos de RAM/SD, la sesión NO se pierde."""
    w = holter_bin.Writer()
    w.header()
    w.ecg(np.full(250 * 40, 8000.0))
    w.events([(15, holter_bin.EVT_TEST, holter_bin.TEST_SD, (120, 80, 10)),
              (15, holter_bin.EVT_TEST, holter_bin.TEST_RAM, (5600, 1100, 300))])
    w.close(end_s=40)
    p = str(tmp_path / "sin_marca.BIN")
    w.save(p)
    R = informe.run(p, str(tmp_path / "out"))
    assert R["no_marker"] and R["period"] is None
    assert R["sys"]["l_max_ms"] == 12.0 and R["sys"]["ram_peak_b"] == 5600 * 16
    assert "AVISO" in informe.resumen_md(R)


def test_ble_cuenta_las_llegadas_que_el_nodo_no_alcanzo_a_imprimir(tmp_path):
    p = tmp_path / "nodo.log"
    p.write_text("t\t#TEST,on\nt\tR,1000000,10\nt\tR,1200000,11\nt\t#TEST,lost,3\nt\tR,1800000,15\n"
                 "t\t#TEST,lost,2\n", encoding="utf-8")
    t, s, lost = ble.read_nodo_log(str(p), with_lost=True)
    assert list(s) == [10, 11, 15] and lost == 5
    res, _ = ble.analyze(str(p))
    assert res["serial_lost"] == 5 and res["got_nodo"] == 3 and res["n_gen"] == 6
