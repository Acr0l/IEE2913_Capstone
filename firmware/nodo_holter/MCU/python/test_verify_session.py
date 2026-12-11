#!/usr/bin/env python3
"""Prueba de verify_session.py con una sesion SINTETICA (mismo formato de tramas que lee read_holter.py).
Solo comprueba que el script lee y evalua bien; no reemplaza grabar una sesion real. Uso: python test_verify_session.py"""
import datetime, os, struct, subprocess, sys, tempfile
import read_holter as rh

T0 = int(datetime.datetime(2026, 10, 17, 8, 0, tzinfo=datetime.timezone.utc).timestamp())


def frame(typ, flags, t, idx, payload):
    p = payload.ljust(500, b"\0")
    body = bytes([rh.SYNC, (typ << 4) | flags]) + struct.pack("<II", t, idx) + p
    return body + struct.pack("<H", rh.crc16_ccitt(body))


def header():
    p = bytearray(500)
    p[0:6] = b"HOLTER"; p[6] = 2
    struct.pack_into("<II", p, 16, 1, T0)
    p[24] = 1
    struct.pack_into("<H", p, 26, 250); p[28] = 12; p[29] = 7
    struct.pack_into("<I", p, 30, 219727); struct.pack_into("<H", p, 34, 250)
    p[48:51] = bytes([1, 0, 0]); p[51] = 100
    struct.pack_into("<I", p, 52, 4000); struct.pack_into("<H", p, 56, 50)
    return frame(rh.T_HEADER, 0, T0, 0, bytes(p))


def events_frame(evs):
    p = bytearray([len(evs)])
    for e in evs:
        p += struct.pack("<IBBhhh", *e)
    return frame(rh.T_EVT, 0, evs[0][0], 0, bytes(p))


def close_frame(end, reason, valid_d, tot_d, valid_n, tot_n):
    p = bytearray(500)
    struct.pack_into("<IB", p, 0, end, reason)
    struct.pack_into("<8H", p, 28, valid_d, tot_d, valid_n, tot_n, 0, 0, 0, 0)
    struct.pack_into("<2H", p, 76, 6100, 0)
    return frame(rh.T_CLOSE, 0, end, 0, bytes(p))


def build(valid_ratio, hours, shutdown):
    evs, slot_t, vd, td, vn, tn, i = [], T0, 0, 0, 0, 0, 0
    # slots absolutos: dia 07:00-22:30 cada 30 min, noche 23:00-06:00 cada 60 min
    day0 = datetime.datetime(2026, 10, 17, tzinfo=datetime.timezone.utc)
    slots = [day0 + datetime.timedelta(hours=7, minutes=30 * k) for k in range(32)]
    slots += [day0 + datetime.timedelta(hours=23 + k) for k in range(8)]
    for s in slots:
        t = int(s.timestamp()); night = t >= int((day0 + datetime.timedelta(hours=23)).timestamp()) or s.hour < 7
        ok = (i % 10) < int(round(valid_ratio * 10)); i += 1
        evs.append((t, 11, 2, 1800, 790, 0))                       # inicio de ciclo (slot), objetivo 180.0, pack 7.90 V
        evs.append((t + 55, 12, 3 if ok else 2, 550, 250, 1800))   # fin de ciclo: valido / invalido, 55.0 s
        if night: tn += 1; vn += ok
        else: td += 1; vd += ok
    n = len(slots)
    for k in range(60):                                             # lecturas de bateria: 8.40 V -> descenso lineal
        t = T0 + int(k * hours * 3600 / 60)
        v = 840 - int(k * (840 - (600 if shutdown else 760)) / 60)
        evs.append((t, 14, 0, v, 100 - k, 0))
    evs.sort()
    data = header()
    for j in range(0, len(evs), 40):
        data += events_frame(evs[j:j + 40])
    data += close_frame(T0 + int(hours * 3600), 1 if shutdown else 0, vd, td, vn, tn)
    return data


def run(data, *extra):
    with tempfile.NamedTemporaryFile(suffix=".BIN", delete=False) as f:
        f.write(data); path = f.name
    try:
        r = subprocess.run([sys.executable, os.path.join(os.path.dirname(__file__), "verify_session.py"), path, *extra],
                           capture_output=True, text=True)
    finally:
        os.unlink(path)
    return r.returncode, r.stdout


def main():
    rc, out = run(build(1.0, 30.0, True))
    assert rc == 0 and "PASA todos" in out, out
    rc, out = run(build(0.5, 30.0, True))
    assert rc == 1 and "FALLA" in out, out
    rc, out = run(build(1.0, 20.0, True))
    assert rc == 1 and "Duracion" in out, out            # 20 h < 24 h y < 28,8 h
    rc, out = run(build(1.0, 26.0, False))
    assert "EXTRAPOLADA" in out or "NO EVALUABLE" in out, out
    print("OK: verify_session.py se comporta como se espera con las 4 sesiones sinteticas")


if __name__ == "__main__":
    main()
