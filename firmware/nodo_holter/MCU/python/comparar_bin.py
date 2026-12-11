#!/usr/bin/env python3
"""
comparar_bin.py - Compara el .BIN de la microSD con el .BIN exportado por el navegador ("Exportar .BIN").

Que deberia dar:
  - El navegador guarda COPIAS de las tramas de la SD (ECG, presion, eventos/alarmas, encabezado), en el mismo orden.
    Por eso toda trama que esta en los dos archivos debe ser IDENTICA byte a byte, incluidas las de alarmas.
  - Al navegador le pueden FALTAR tramas del final (lo que no alcanzo a copiar antes de Detener) y casi siempre la de
    CIERRE: eso es normal y se informa aparte, no es un error.
  - Es un error: una trama distinta, una trama danada (CRC) o una trama que esta en el navegador y no en la SD.

Uso:
    python comparar_bin.py 26103001.BIN holter_20261030_1000_f0.BIN
    (primero el de la SD, despues el del navegador; si la SD se reabrio por un error, comparar archivo por archivo: _f0, _f1...)
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import read_holter as rh  # noqa: E402

TIPO = {rh.T_HEADER: "encabezado", rh.T_ECG: "ECG", rh.T_PRS: "presion", rh.T_EVT: "eventos",
        rh.T_CLOSE: "cierre", rh.T_IMU: "IMU"}


def tramas(path):
    with open(path, "rb") as f:
        data = f.read()
    return [data[k * rh.FRAME:(k + 1) * rh.FRAME] for k in range(len(data) // rh.FRAME)], len(data) % rh.FRAME


def valida(fr):
    return fr[0] == rh.SYNC and struct.unpack_from("<H", fr, 510)[0] == rh.crc16_ccitt(fr[:510])


def tipo(fr):
    return TIPO.get(fr[1] >> 4, "tipo %d" % (fr[1] >> 4)) if valida(fr) else "danada"


def sesion(frs):
    if frs and valida(frs[0]) and frs[0][1] >> 4 == rh.T_HEADER:
        return rh.parse_header(frs[0][10:510])["session_id"]
    return None


def comparar(sd_path, nav_path):
    sd, sd_extra = tramas(sd_path)
    nav, nav_extra = tramas(nav_path)
    out, errores = [], 0
    out.append("SD:        %s  (%d tramas)" % (os.path.basename(sd_path), len(sd)))
    out.append("Navegador: %s  (%d tramas)" % (os.path.basename(nav_path), len(nav)))

    s_sd, s_nav = sesion(sd), sesion(nav)
    if s_sd is None or s_nav is None or s_sd != s_nav:
        out.append("ERROR: no son la misma sesion (encabezado SD: %s, navegador: %s). No se compara." % (s_sd, s_nav))
        return out, 1
    out.append("Sesion %d en los dos archivos." % s_sd)
    for nombre, extra in (("SD", sd_extra), ("navegador", nav_extra)):
        if extra:
            out.append("AVISO: el archivo de %s tiene %d bytes sobrantes al final (trama incompleta)." % (nombre, extra))

    # 1) Tramas presentes en los dos: deben ser identicas
    comunes = min(len(sd), len(nav))
    iguales, por_tipo, distintas = 0, {}, []
    for k in range(comunes):
        t = tipo(sd[k])
        c = por_tipo.setdefault(t, [0, 0])
        if sd[k] == nav[k]:
            iguales += 1
            c[0] += 1
        else:
            c[1] += 1
            distintas.append(k)
    out.append("")
    out.append("1) Tramas en los dos archivos: %d" % comunes)
    for t, (ok, mal) in por_tipo.items():
        out.append("     %-11s %6d identicas%s" % (t, ok, ("   %d DISTINTAS" % mal) if mal else ""))
    for k in distintas[:20]:
        a, b = sd[k], nav[k]
        dif = [i for i in range(rh.FRAME) if a[i] != b[i]]
        out.append("     DISTINTA #%d (SD: %s, navegador: %s): %d bytes distintos, el primero en el byte %d"
                   % (k, tipo(a), tipo(b), len(dif), dif[0]))
    if len(distintas) > 20:
        out.append("     ... y %d tramas distintas mas" % (len(distintas) - 20))
    errores += len(distintas)
    danadas = [k for k in range(len(sd)) if not valida(sd[k])]
    if danadas:
        out.append("     AVISO: la SD tiene %d trama(s) danada(s) (CRC), p. ej. #%d" % (len(danadas), danadas[0]))
        errores += len(danadas)

    # 2) Tramas que estan solo en la SD (no copiadas): normal al final
    out.append("")
    if len(sd) > len(nav):
        faltan = sd[len(nav):]
        cuenta = {}
        for fr in faltan:
            cuenta[tipo(fr)] = cuenta.get(tipo(fr), 0) + 1
        ecg = [struct.unpack_from("<I", fr, 6)[0] for fr in faltan if valida(fr) and fr[1] >> 4 == rh.T_ECG]
        seg = (" (ECG desde el segundo %.0f al %.0f)" % (min(ecg) / 250.0, max(ecg) / 250.0 + 1)) if ecg else ""
        out.append("2) Solo en la SD (el navegador no las alcanzo a copiar): %d tramas: %s%s"
                   % (len(faltan), ", ".join("%s %d" % kv for kv in cuenta.items()), seg))
        out.append("   Es normal: la copia avanza con la pagina abierta y la trama de cierre se escribe al Detener.")
    else:
        out.append("2) Solo en la SD: ninguna (el navegador copio todo).")

    # 3) Tramas que estan solo en el navegador: no deberia pasar
    if len(nav) > len(sd):
        out.append("3) ERROR: el navegador tiene %d tramas que la SD no tiene (¿archivo de otra sesion o SD truncada?)."
                   % (len(nav) - len(sd)))
        errores += len(nav) - len(sd)
    else:
        out.append("3) Solo en el navegador: ninguna.")

    out.append("")
    if errores == 0:
        out.append("RESULTADO: OK. Las %d tramas copiadas son identicas byte a byte a la SD." % comunes)
    else:
        out.append("RESULTADO: %d PROBLEMA(S). Revisar las tramas indicadas arriba." % errores)
    return out, errores


def main():
    ap = argparse.ArgumentParser(description="Compara el .BIN de la SD con el exportado por el navegador.")
    ap.add_argument("sd", help=".BIN de la microSD")
    ap.add_argument("navegador", help=".BIN exportado por el navegador")
    a = ap.parse_args()
    out, err = comparar(a.sd, a.navegador)
    print("\n".join(out))
    sys.exit(1 if err else 0)


if __name__ == "__main__":
    main()
