#!/usr/bin/env python3
"""
traductor_bin.py - Traduce un .BIN del Holter a texto, CSV o JSON: una fila por trama (y una por evento).

Sirve para el .BIN de la microSD y para el que exporta el navegador ("Exportar .BIN"): son el mismo formato.

Uso:
    python traductor_bin.py 26103001.BIN                          # texto en pantalla
    python traductor_bin.py 26103001.BIN --out sesion.txt
    python traductor_bin.py 26103001.BIN --sin-ecg                # oculta las filas de ECG (una por segundo)
    python traductor_bin.py 26103001.BIN --solo presion eventos   # solo esos tipos
    python traductor_bin.py 26103001.BIN --desde 10:15 --hasta 10:45   # por hora del RTC (o --desde 600 = segundos)
    python traductor_bin.py 26103001.BIN --formato csv --out sesion.csv
    python traductor_bin.py 26103001.BIN --formato json --out sesion.json

Presion: cada trama se convierte a mmHg con el cero de SU ciclo (promedio de las primeras 50 muestras del ciclo, que
son la ventana de auto-cero del firmware), no con el cero de calibracion del encabezado. Se informa el numero de ciclo.

Solo usa la biblioteca estandar y read_holter.py (debe estar en la misma carpeta).
"""
import argparse
import csv
import io
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import read_holter as rh  # noqa: E402  (formato, CRC y textos de los eventos)

TIPO = {rh.T_HEADER: "ENCABEZADO", rh.T_ECG: "ECG", rh.T_PRS: "PRESION", rh.T_EVT: "EVENTOS",
        rh.T_CLOSE: "CIERRE", rh.T_IMU: "IMU"}
SOLO = {"encabezado": rh.T_HEADER, "ecg": rh.T_ECG, "presion": rh.T_PRS, "eventos": rh.T_EVT, "cierre": rh.T_CLOSE}
FS = 250
PRS_STEP = 5                 # muestras de 250 Hz entre dos de presion (50 Hz)
CICLO_GAP = 5 * FS           # mas de 5 s sin presion = otro ciclo
ZERO_N = 50
COLUMNAS = ["trama", "tipo", "fecha", "hora", "t_sesion_s", "idx", "banderas", "detalle", "n_muestras", "min", "max",
            "latidos", "electrodo_suelto", "sin_dato", "ciclo", "mmhg_min", "mmhg_max", "evento", "codigo"]


def parse_hora(txt, inicio):
    """HH:MM[:SS] (hora del RTC, mismo dia o el siguiente) o segundos desde el inicio -> segundos desde el inicio."""
    if txt is None:
        return None
    if ":" not in txt:
        return float(txt)
    p = [int(x) for x in txt.split(":")] + [0]
    s = p[0] * 3600 + p[1] * 60 + p[2]
    rel = s - inicio % 86400
    return rel + 86400 if rel < 0 else rel


def fila_encabezado(p):
    h = rh.parse_header(p)
    bat = "sin dato" if h["battery_pct"] == 0xFF else "%d %%" % h["battery_pct"]
    txt = ("sesion %d, inicio %s, firmware %d.%d.%d, formato v%d, bateria %s"
           % (h["session_id"], rh.fmt_t(h["start_epoch"]), *h["fw"], h["version"], bat))
    if h["version"] >= 3:
        txt += ", archivo %d, cero presion %.2f mV, %.4f mV/mmHg" % (h["file_seq"], h["prs_zero_mv"],
                                                                     h["prs_mv_per_mmhg"])
    return txt, h


def datos_ecg(p, idx, h):
    w = struct.unpack("<250H", p)
    datos = [x & rh.ECG_CODE_MASK for x in w if x != rh.NO_DATA]
    sin_dato = sum(1 for x in w if x == rh.NO_DATA)
    latidos = sum(1 for x in w if x != rh.NO_DATA and x & rh.ECG_RMARK)
    suelto = sum(1 for x in w if x != rh.NO_DATA and x & rh.ECG_LEADOFF)
    uv = (h["uv_per_code_x1000"] / 1000.0) if h else 219.727
    d = dict(n_muestras=250 - sin_dato, min=min(datos) if datos else None, max=max(datos) if datos else None,
             latidos=latidos, electrodo_suelto=suelto, sin_dato=sin_dato)
    rango = ("codigo %d..%d (%.0f..%.0f mV en el pin)" % (d["min"], d["max"], d["min"] * uv / 1000, d["max"] * uv / 1000)
             if datos else "sin datos")
    d["detalle"] = ("segundo %.0f (idx %d): %d muestras, %s, latidos %d, electrodo suelto %d, sin dato %d"
                    % (idx / float(FS), idx, d["n_muestras"], rango, latidos, suelto, sin_dato))
    return d


class Ciclos:
    """Asigna cada trama de presion a su ciclo y calcula el cero del ciclo con sus primeras ZERO_N muestras."""

    def __init__(self, tramas_prs, h):
        self.h = h
        self.por_trama = {}
        self.ceros = {}
        ciclo, fin_prev, acum = 0, None, []
        for k, idx, dc in tramas_prs:
            if fin_prev is None or idx - fin_prev > CICLO_GAP:
                ciclo += 1
                acum = []
            if len(acum) < ZERO_N:
                acum.extend(dc[:ZERO_N - len(acum)])
                self.ceros[ciclo] = sum(acum) / len(acum)
            self.por_trama[k] = ciclo
            fin_prev = idx + PRS_STEP * len(dc)

    def mmhg(self, k, codigos):
        if not self.h or not self.h.get("prs_mv_per_mmhg"):
            return None
        c = self.por_trama[k]
        mv = self.h["uv_per_code_x1000"] / 1e6
        return [(x - self.ceros[c]) * mv / self.h["prs_mv_per_mmhg"] for x in codigos]


def datos_presion(p, idx, k, ciclos):
    n = struct.unpack_from("<H", p, 0)[0]
    v = struct.unpack_from("<%dH" % (2 * n), p, 2)
    dc = v[0::2]
    c = ciclos.por_trama.get(k)
    d = dict(n_muestras=n, min=min(dc) if n else None, max=max(dc) if n else None, ciclo=c)
    txt = "ciclo %s, en %.1f s (idx %d): %d pares DC/AC (%.1f s), DC codigo %s..%s" % (
        c, idx / float(FS), idx, n, n / 50.0, d["min"], d["max"])
    mm = ciclos.mmhg(k, dc) if n else None
    if mm:
        d.update(mmhg_min=round(min(mm), 1), mmhg_max=round(max(mm), 1))
        txt += " (%.1f..%.1f mmHg)" % (d["mmhg_min"], d["mmhg_max"])
    d["detalle"] = txt
    return d


def eventos(p):
    out = []
    for i in range(p[0]):
        t, kind, code, a, b, c = struct.unpack_from("<IBBhhh", p, 1 + 12 * i)
        out.append(dict(t=t, evento=rh.EVT_KIND.get(kind, str(kind)), codigo=code,
                        detalle=rh.describe_event(kind, code, (a, b, c))))
    return out


def datos_cierre(p):
    end, reason = struct.unpack_from("<IB", p, 0)
    total, frames = struct.unpack_from("<2I", p, 8)
    d_ecg, d_prs, d_evt = struct.unpack_from("<3I", p, 64)
    return dict(detalle="fin %s, %s, %d muestras de ECG, %d tramas; bloques perdidos: ECG %d, presion %d, eventos %d"
                % (rh.fmt_t(end), rh.STOP_REASON.get(reason, "motivo %d" % reason), total, frames, d_ecg, d_prs,
                   d_evt))


def leer(path):
    with open(path, "rb") as f:
        data = f.read()
    tramas = []
    for k in range(len(data) // rh.FRAME):
        fr = data[k * rh.FRAME:(k + 1) * rh.FRAME]
        ok = fr[0] == rh.SYNC and struct.unpack_from("<H", fr, 510)[0] == rh.crc16_ccitt(fr[:510])
        tramas.append((k, fr, ok))
    return data, tramas


def traducir(path, sin_ecg=False, solo=None, desde=None, hasta=None):
    """Lista de filas (dict con COLUMNAS) y el resumen."""
    data, tramas = leer(path)
    h = None
    for _, fr, ok in tramas:
        if ok and fr[1] >> 4 == rh.T_HEADER:
            h = rh.parse_header(fr[10:510])
            break
    inicio = h["start_epoch"] if h else None
    desde_s = parse_hora(desde, inicio) if inicio is not None else None
    hasta_s = parse_hora(hasta, inicio) if inicio is not None else None
    prs = [(k, struct.unpack_from("<I", fr, 6)[0],
            struct.unpack_from("<%dH" % (2 * struct.unpack_from("<H", fr, 10)[0]), fr, 12)[0::2])
           for k, fr, ok in tramas if ok and fr[1] >> 4 == rh.T_PRS]
    prs.sort(key=lambda x: x[1])
    ciclos = Ciclos(prs, h)
    filas, cuenta = [], {}
    for k, fr, ok in tramas:
        if not ok:
            cuenta["DANADA"] = cuenta.get("DANADA", 0) + 1
            filas.append(dict(trama=k, tipo="DANADA", detalle="sincronia o CRC incorrectos"))
            continue
        typ, flags = fr[1] >> 4, fr[1] & 0x0F
        t, idx = struct.unpack_from("<II", fr, 2)
        p = fr[10:510]
        nombre = TIPO.get(typ, "TIPO %d" % typ)
        cuenta[nombre] = cuenta.get(nombre, 0) + 1
        if solo and typ not in solo:
            continue
        if typ == rh.T_ECG and sin_ecg:
            continue
        t_rel = (t - inicio) if inicio is not None else None
        if t_rel is not None and ((desde_s is not None and t_rel < desde_s) or (hasta_s is not None and t_rel > hasta_s)):
            if typ not in (rh.T_HEADER, rh.T_EVT):      # los eventos se filtran uno por uno (abajo)
                continue
        base = dict(trama=k, tipo=nombre, fecha=rh.fmt_t(t)[:10], hora=rh.fmt_t(t)[11:], t_sesion_s=t_rel, idx=idx,
                    banderas="" if flags == 0 else rh.flags_str(flags))
        if typ == rh.T_HEADER:
            base["detalle"] = fila_encabezado(p)[0]
            filas.append(base)
        elif typ == rh.T_ECG:
            filas.append(dict(base, **datos_ecg(p, idx, h)))
        elif typ == rh.T_PRS:
            filas.append(dict(base, **datos_presion(p, idx, k, ciclos)))
        elif typ == rh.T_EVT:
            for ev in eventos(p):
                et = ev.pop("t")
                er = (et - inicio) if inicio is not None else None
                if er is not None and ((desde_s is not None and er < desde_s) or (hasta_s is not None and er > hasta_s)):
                    continue
                filas.append(dict(base, fecha=rh.fmt_t(et)[:10], hora=rh.fmt_t(et)[11:], t_sesion_s=er, **ev))
        elif typ == rh.T_CLOSE:
            filas.append(dict(base, **datos_cierre(p)))
        else:
            filas.append(dict(base, detalle="(no se traduce)"))
    resumen = dict(archivo=os.path.basename(path), tramas=len(data) // rh.FRAME,
                   bytes_sobrantes=len(data) % rh.FRAME, por_tipo=cuenta,
                   inicio=rh.fmt_t(inicio) if inicio is not None else None,
                   ciclos_presion=len(ciclos.ceros), sin_cierre="CIERRE" not in cuenta)
    return filas, resumen


def como_texto(filas, resumen):
    out, fecha = [], None
    for f in filas:
        if f.get("fecha") and f["fecha"] != fecha:
            fecha = f["fecha"]
            out.append("---- %s ----" % fecha)
        if f["tipo"] == "EVENTOS" and "evento" in f:
            out.append("        %s  %-13s %s" % (f["hora"], f["evento"], f["detalle"]))
        elif f["tipo"] == "DANADA":
            out.append("#%-6d DANADA      (%s)" % (f["trama"], f["detalle"]))
        else:
            marcas = "  [%s]" % f["banderas"] if f.get("banderas") else ""
            out.append("#%-6d %-11s %s  %s%s" % (f["trama"], f["tipo"], f["hora"], f["detalle"], marcas))
    out += ["", "Archivo: %s (%d tramas de 512 B%s)" % (
        resumen["archivo"], resumen["tramas"],
        ", %d bytes sobrantes al final" % resumen["bytes_sobrantes"] if resumen["bytes_sobrantes"] else ""),
        "Inicio: %s, ciclos de presion: %d" % (resumen["inicio"], resumen["ciclos_presion"]),
        "Tramas por tipo: " + ", ".join("%s %d" % kv for kv in resumen["por_tipo"].items())]
    if resumen["sin_cierre"]:
        out.append("Sin trama de CIERRE (normal en la copia del navegador o si el equipo se apago sin Detener).")
    return "\n".join(out) + "\n"


def como_csv(filas):
    buf = io.StringIO()
    w = csv.DictWriter(buf, fieldnames=COLUMNAS, extrasaction="ignore")
    w.writeheader()
    for f in filas:
        w.writerow({k: ("" if v is None else v) for k, v in f.items()})
    return buf.getvalue()


def main():
    ap = argparse.ArgumentParser(description="Traduce un .BIN del Holter a texto, CSV o JSON, una fila por trama.")
    ap.add_argument("bin", help="archivo .BIN (de la SD o exportado del navegador)")
    ap.add_argument("--out", help="guardar en este archivo en vez de imprimir")
    ap.add_argument("--formato", choices=("texto", "csv", "json"), default="texto")
    ap.add_argument("--sin-ecg", action="store_true", help="ocultar las filas de ECG")
    ap.add_argument("--solo", nargs="+", choices=sorted(SOLO), help="mostrar solo estos tipos de trama")
    ap.add_argument("--desde", help="HH:MM[:SS] del RTC o segundos desde el inicio")
    ap.add_argument("--hasta", help="HH:MM[:SS] del RTC o segundos desde el inicio")
    a = ap.parse_args()
    solo = {SOLO[s] for s in a.solo} if a.solo else None
    filas, resumen = traducir(a.bin, a.sin_ecg, solo, a.desde, a.hasta)
    if a.formato == "csv":
        txt = como_csv(filas)
    elif a.formato == "json":
        txt = json.dumps(dict(resumen=resumen, filas=filas), ensure_ascii=False, indent=1)
    else:
        txt = como_texto(filas, resumen)
    if a.out:
        with open(a.out, "w", encoding="utf-8", newline="") as f:
            f.write(txt)
        print("Listo: %s (%d filas)" % (a.out, len(filas)))
    else:
        sys.stdout.write(txt)


if __name__ == "__main__":
    main()
