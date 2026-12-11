"""sesion.py - Cronograma de la sesion de validacion (PROTOCOLO_VALIDACION.md §6, version 6) y ventanas del ECG.

Todo en segundos desde que se aprieta Iniciar (= idx 0 del ECG). Cambiar aqui si cambia el protocolo: las figuras
y el analisis toman los bloques de esta tabla.

Version 6: UNA sesion de 15 min, tres fases de 5 min (reposo, ejercicio, golpes), una medicion de presion en cada
una y TODAS las ventanas de 30 s del ECG entran al resultado: sin margenes de transicion y sin excluir los ciclos de
presion. Cada ventana lleva una etiqueta que dice si se cruzo con un ciclo de presion, para poder informar tambien el
SNR con y sin presion (sin botar ninguna).
"""
from dataclasses import dataclass

import numpy as np

from holter_bin import EVT_CYCLE_START, EVT_CYCLE_END, FS


@dataclass(frozen=True)
class Block:
    name: str        # condicion para el ECG ("Reposo", "Ejercicio", "Golpes")
    t0: float
    t1: float
    margin: float    # se descarta al principio y al final del bloque (0: se usa todo)


SESSION_S = 15 * 60
BLOCKS = (
    Block("Reposo", 0, 300, 0),
    Block("Ejercicio", 300, 600, 0),
    Block("Golpes", 600, 900, 0),
)
ECG_CONDITIONS = ("Reposo", "Ejercicio", "Golpes")
# Periodo fijo del build de prueba (HOLTER_TEST_NIBP_PERIOD_S en app_config.h). El informe avisa si el .BIN trae otro.
TEST_PERIOD_S = 330
# Presion: la medicion de arranque (60 s) y los slots del periodo fijo: 330 s (5:30) y 660 s (11:00).
PRESSURE_SLOTS = (("P1", 60, "Reposo"), ("P2", TEST_PERIOD_S, "Ejercicio"), ("P3", 2 * TEST_PERIOD_S, "Golpes"))
WINDOW_S = 30.0
COLORS = {"Reposo": "#dbe9f6", "Ejercicio": "#fde6cc", "Golpes": "#f5d5d5"}


def block_at(t):
    for b in BLOCKS:
        if b.t0 <= t < b.t1:
            return b
    return None


def nibp_intervals(sess):
    """[(t_ini, t_fin)] de cada ciclo de presion segun los eventos 11/12 (s de sesion). Un inicio sin fin dura
    hasta el siguiente evento de inicio o 150 s."""
    starts = sorted(e[0] for e in sess.events_of(EVT_CYCLE_START))
    ends = sorted(e[0] for e in sess.events_of(EVT_CYCLE_END))
    out = []
    for i, s in enumerate(starts):
        nxt = starts[i + 1] if i + 1 < len(starts) else np.inf
        e = next((x for x in ends if s <= x < nxt), None)
        out.append((float(s), float(e if e is not None else min(s + 150.0, nxt))))
    return out


def ecg_windows(sess=None, nibp=None):
    """Ventanas de 30 s del ECG: [(cond, t0, t1, con_presion)]. Ninguna se excluye; con_presion = True si la ventana
    se cruza con un ciclo de presion (eventos 11/12 del .BIN)."""
    if nibp is None:
        nibp = nibp_intervals(sess) if sess is not None else []
    out = []
    for b in BLOCKS:
        if b.name not in ECG_CONDITIONS:
            continue
        t = b.t0 + b.margin
        while t + WINDOW_S <= b.t1 - b.margin + 1e-9:
            w0, w1 = t, t + WINDOW_S
            out.append((b.name, w0, w1, any(w0 < z and w1 > a for a, z in nibp)))
            t += WINDOW_S
    return out


def sample_range(t0, t1):
    return int(round(t0 * FS)), int(round(t1 * FS))
