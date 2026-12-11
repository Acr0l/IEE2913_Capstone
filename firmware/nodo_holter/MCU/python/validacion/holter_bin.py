"""holter_bin.py - Archivo de sesion del Holter (.BIN, sd_format.h) -> arrays numpy, y escritor para las pruebas.

Lectura: valida sincronia y CRC de cada trama con el mismo codigo de python/read_holter.py (que sigue siendo el lector
de referencia), y entrega todo con el ORIGEN DE TIEMPO DE LA SESION:
    - ECG y presion por indice de muestra a 250 Hz: t = idx / 250 s desde la primera muestra de la sesion;
    - eventos por la hora del RTC: t = t_unix - start_epoch del encabezado (resolucion 1 s).

El pipeline de validacion (PROTOCOLO_VALIDACION.md) exige la marca del BUILD DE PRUEBA (evento 18 code 2):
`require_test_build()` rechaza un archivo de produccion para que no se analice por error.
"""
import os
import struct
import sys
from dataclasses import dataclass, field

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import read_holter as rh  # noqa: E402  (lector de referencia: CRC y encabezado)

FRAME = rh.FRAME
FS = 250
PRS_DECIM = 5                      # muestras de 250 Hz entre dos de presion (50 Hz)
T_HEADER, T_ECG, T_PRS, T_EVT, T_CLOSE = rh.T_HEADER, rh.T_ECG, rh.T_PRS, rh.T_EVT, rh.T_CLOSE
FLAG_SETTLING, FLAG_TIME_INVALID, FLAG_GAP, FLAG_LEADOFF = 1, 2, 4, 8

EVT_NIBP, EVT_ABORT, EVT_CYCLE_START, EVT_CYCLE_END, EVT_TEST = 3, 7, 11, 12, 18
TEST_SD, TEST_RAM, TEST_MARKER = 0, 1, 2
OUT_SKIPPED, OUT_ABORTED, OUT_INVALID, OUT_VALID = 0, 1, 2, 3


class NotTestBuild(Exception):
    """El .BIN no trae la marca del build de prueba (evento 18 code 2)."""


@dataclass
class Session:
    path: str
    header: dict
    close: dict
    # ECG, una posicion por muestra desde idx 0 hasta la ultima: NaN = sin dato (hueco o relleno)
    ecg_code: np.ndarray            # float64, codigo ADC crudo
    ecg_leadoff: np.ndarray         # bool, electrodo suelto en esa muestra (v4)
    ecg_rmark: np.ndarray           # bool, latido informado por el firmware (v4)
    ecg_settling: np.ndarray        # bool, la trama tenia la bandera "estabilizando"
    ecg_gaps: int                   # discontinuidades del idx de ECG (cada una = 1 corte de continuidad)
    # Presion, una entrada por muestra de 50 Hz, en orden de archivo
    prs_idx: np.ndarray             # int64, en unidades de 250 Hz (misma base que el ECG)
    prs_dc: np.ndarray              # float64, codigo
    prs_ac: np.ndarray              # float64, codigo
    prs_frame: np.ndarray           # int64, numero de trama de presion a la que pertenece la muestra
    prs_frame_n: list               # n de cada trama de presion
    events: list                    # [(t_rel_s, kind, code, (v0, v1, v2))]
    bad_frames: int = 0
    extra: dict = field(default_factory=dict)

    @property
    def start_epoch(self):
        return self.header["start_epoch"]

    @property
    def mv_per_code(self):
        return self.header["uv_per_code_x1000"] / 1000.0 / 1000.0

    @property
    def prs_mmhg_per_code(self):
        return self.mv_per_code / self.header.get("prs_mv_per_mmhg", 8.3333)

    def events_of(self, kind, code=None):
        return [e for e in self.events if e[1] == kind and (code is None or e[2] == code)]


def load(path):
    """Lee el .BIN completo. Las tramas danadas se descartan (se cuentan en bad_frames)."""
    with open(path, "rb") as f:
        data = f.read()
    header = None
    close = None
    ecg_frames = {}
    prs = []
    events_raw = []
    bad = 0
    for off in range(0, len(data) - FRAME + 1, FRAME):
        fr = data[off:off + FRAME]
        if fr[0] != rh.SYNC or struct.unpack_from("<H", fr, 510)[0] != rh.crc16_ccitt(fr[:510]):
            bad += 1
            continue
        typ, flags = fr[1] >> 4, fr[1] & 0x0F
        t, idx = struct.unpack_from("<II", fr, 2)
        p = fr[10:510]
        if typ == T_HEADER and header is None:
            header = rh.parse_header(p)
        elif typ == T_ECG:
            ecg_frames[idx] = (np.frombuffer(p, dtype="<u2").copy(), flags)
        elif typ == T_PRS:
            n = struct.unpack_from("<H", p, 0)[0]
            vals = np.frombuffer(p, dtype="<u2", count=2 * n, offset=2).astype(np.float64)
            prs.append((idx, flags, vals[0::2], vals[1::2]))
        elif typ == T_EVT:
            for i in range(p[0]):
                et, kind, code, a, b, c = struct.unpack_from("<IBBhhh", p, 1 + 12 * i)
                events_raw.append((et, kind, code, (a, b, c)))
        elif typ == T_CLOSE:
            close = _parse_close(p)
    if header is None:
        raise ValueError("%s: sin trama de encabezado valida" % path)

    # ECG en una grilla continua
    n_total = (max(ecg_frames) + rh.ECG_PER_FRAME) if ecg_frames else 0
    code = np.full(n_total, np.nan)
    lead = np.zeros(n_total, bool)
    rmark = np.zeros(n_total, bool)
    settling = np.zeros(n_total, bool)
    for idx, (w, flags) in ecg_frames.items():
        sl = slice(idx, idx + rh.ECG_PER_FRAME)
        valid = w != rh.NO_DATA
        c = np.where(valid, w & rh.ECG_CODE_MASK, 0).astype(np.float64)
        c[~valid] = np.nan
        code[sl] = c
        lead[sl] = valid & ((w & rh.ECG_LEADOFF) != 0)
        rmark[sl] = valid & ((w & rh.ECG_RMARK) != 0)
        if flags & FLAG_SETTLING:
            settling[sl] = True
    # discontinuidades: transiciones dato -> sin dato dentro del registro (huecos internos)
    have = ~np.isnan(code)
    gaps = 0
    if have.any():
        first, last = np.argmax(have), len(have) - 1 - np.argmax(have[::-1])
        inner = have[first:last + 1]
        gaps = int(np.sum(inner[1:] & ~inner[:-1]))

    pidx, pdc, pac, pfr, pn = [], [], [], [], []
    for k, (idx0, _flags, dc, ac) in enumerate(prs):
        n = len(dc)
        pidx.append(idx0 + PRS_DECIM * np.arange(n, dtype=np.int64))
        pdc.append(dc)
        pac.append(ac)
        pfr.append(np.full(n, k, np.int64))
        pn.append(n)
    cat = (lambda xs, dt: np.concatenate(xs).astype(dt) if xs else np.zeros(0, dt))
    t0 = header["start_epoch"]
    events = [(et - t0, kind, code_, v) for (et, kind, code_, v) in events_raw]
    return Session(path=path, header=header, close=close, ecg_code=code, ecg_leadoff=lead, ecg_rmark=rmark,
                   ecg_settling=settling, ecg_gaps=gaps, prs_idx=cat(pidx, np.int64), prs_dc=cat(pdc, np.float64),
                   prs_ac=cat(pac, np.float64), prs_frame=cat(pfr, np.int64), prs_frame_n=pn, events=events,
                   bad_frames=bad)


def _parse_close(p):
    end, reason = struct.unpack_from("<IB", p, 0)
    total, frames, dropped, werr, maxlat = struct.unpack_from("<5I", p, 8)
    d_ecg, d_prs, d_evt = struct.unpack_from("<3I", p, 64)
    return dict(end=end, reason=reason, total_samples=total, frames=frames, dropped_blocks=dropped,
                write_errors=werr, max_latency_ms=maxlat, dropped_ecg=d_ecg, dropped_prs=d_prs, dropped_events=d_evt)


def require_test_build(s):
    """Devuelve (periodo_presion_s, version, ram_estatica_B) de la marca del build de prueba, o NotTestBuild."""
    m = s.events_of(EVT_TEST, TEST_MARKER)
    if not m:
        raise NotTestBuild("%s no trae la marca del BUILD DE PRUEBA (evento 18 code 2): se grabo con el firmware de "
                           "produccion o con uno anterior. Repetir la sesion con holter_test.conf." % s.path)
    _, _, _, (period, ver, ram16) = m[0]
    return period, ver, ram16 * 16


# ======================================================================================================================
#  Escritor (solo para las pruebas: genera .BIN sinteticos con exactamente el formato del firmware)
# ======================================================================================================================
def _finish(payload, typ, flags, t, idx):
    fr = bytearray(FRAME)
    fr[0] = rh.SYNC
    fr[1] = ((typ & 0x0F) << 4) | (flags & 0x0F)
    struct.pack_into("<II", fr, 2, t, idx)
    fr[10:10 + len(payload)] = payload
    struct.pack_into("<H", fr, 510, rh.crc16_ccitt(bytes(fr[:510])))
    return bytes(fr)


class Writer:
    """Arma un .BIN en memoria: header(), ecg(), pressure(), events(), close(), y luego save(path)."""

    def __init__(self, start_epoch=1793000000, uv_per_code_x1000=219727, mv_per_mmhg=8.3333, zero_mv=190.8):
        self.start = start_epoch
        self.frames = []
        self.uv = uv_per_code_x1000
        self.mv_per_mmhg = mv_per_mmhg
        self.zero_mv = zero_mv

    def header(self):
        p = bytearray(500)
        p[0:6] = b"HOLTER"
        p[6] = 4
        struct.pack_into("<II", p, 16, self.start, self.start)
        p[24] = 1
        struct.pack_into("<H", p, 26, FS)
        p[28] = 14
        p[29] = 7
        struct.pack_into("<I", p, 30, self.uv)
        struct.pack_into("<H", p, 34, rh.ECG_PER_FRAME)
        struct.pack_into("<H", p, 56, 50)
        struct.pack_into("<I", p, 60, int(round(self.zero_mv * 100)))
        struct.pack_into("<I", p, 64, int(round(self.mv_per_mmhg * 10000)))
        self.frames.append(_finish(bytes(p), T_HEADER, 0, self.start, 0))

    def ecg(self, codes, leadoff=None, rmark=None, settling_until=0):
        """codes: array de codigos (NaN = sin dato). Se trocea en tramas de 250 alineadas a idx 0."""
        codes = np.asarray(codes, dtype=np.float64)
        n = len(codes)
        lead = np.zeros(n, bool) if leadoff is None else np.asarray(leadoff, bool)
        rm = np.zeros(n, bool) if rmark is None else np.asarray(rmark, bool)
        for k in range(0, n, rh.ECG_PER_FRAME):
            seg = codes[k:k + rh.ECG_PER_FRAME]
            if np.all(np.isnan(seg)):
                continue
            w = np.full(rh.ECG_PER_FRAME, rh.NO_DATA, np.uint16)
            m = ~np.isnan(seg)
            w[:len(seg)][m] = (np.clip(seg[m], 0, 16383).astype(np.uint16)
                               | np.where(lead[k:k + len(seg)][m], rh.ECG_LEADOFF, 0).astype(np.uint16)
                               | np.where(rm[k:k + len(seg)][m] & ~lead[k:k + len(seg)][m], rh.ECG_RMARK, 0).astype(np.uint16))
            flags = (FLAG_SETTLING if k < settling_until else 0) | (FLAG_LEADOFF if lead[k:k + len(seg)].any() else 0)
            self.frames.append(_finish(w.astype("<u2").tobytes(), T_ECG, flags, self.start + k // FS, k))

    def pressure(self, idx0, dc, ac, per_frame=120):
        """Muestras de 50 Hz desde idx0 (unidades de 250 Hz), en tramas de hasta per_frame pares."""
        dc = np.asarray(dc)
        ac = np.asarray(ac)
        for k in range(0, len(dc), per_frame):
            d, a = dc[k:k + per_frame], ac[k:k + per_frame]
            p = bytearray(500)
            struct.pack_into("<H", p, 0, len(d))
            inter = np.empty(2 * len(d), np.uint16)
            inter[0::2] = np.clip(np.round(d), 0, 16383)
            inter[1::2] = np.clip(np.round(a), 0, 16383)
            p[2:2 + 4 * len(d)] = inter.astype("<u2").tobytes()
            i0 = idx0 + PRS_DECIM * k
            self.frames.append(_finish(bytes(p), T_PRS, 0, self.start + i0 // FS, i0))

    def events(self, evs):
        """evs: [(t_rel_s, kind, code, (v0, v1, v2))], de a 41 por trama."""
        for k in range(0, len(evs), 41):
            chunk = evs[k:k + 41]
            p = bytearray(500)
            p[0] = len(chunk)
            for i, (t, kind, code, v) in enumerate(chunk):
                struct.pack_into("<IBBhhh", p, 1 + 12 * i, self.start + int(t), kind, code, *v)
            self.frames.append(_finish(bytes(p), T_EVT, 0, self.start + int(chunk[0][0]), k))

    def close(self, dropped_ecg=0, dropped_prs=0, max_latency_ms=0, end_s=900):
        p = bytearray(500)
        struct.pack_into("<IB", p, 0, self.start + end_s, 0)
        struct.pack_into("<5I", p, 8, 0, len(self.frames), dropped_ecg + dropped_prs, 0, max_latency_ms)
        struct.pack_into("<3I", p, 64, dropped_ecg, dropped_prs, 0)
        struct.pack_into("<2H", p, 76, 7000, 0)
        self.frames.append(_finish(bytes(p), T_CLOSE, 0, self.start + end_s, 0))

    def save(self, path):
        with open(path, "wb") as f:
            for fr in self.frames:
                f.write(fr)
