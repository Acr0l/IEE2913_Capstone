"""sistema.py - RAM ocupada y latencia de escritura de la SD, desde los eventos 18 del build de prueba
(PROTOCOLO_VALIDACION.md §3, §4 y §6; firmware: test_instr.c).

  evento 18 code 0  v = L_SD max (0,1 ms), L_SD media (0,1 ms), tramas medidas   (ventana de 10 s)
  evento 18 code 1  v = RAM ocupada pico (16 B), heap max (B), menor pila libre (B)
  evento 18 code 2  v = periodo de presion (s), version, RAM estatica (16 B)       (cada 10 s, redundante)
El maximo de los maximos por ventana ES el maximo global de L_SD (lo que decide el criterio de 1,2 s).
"""
import numpy as np

from holter_bin import EVT_TEST, TEST_RAM, TEST_SD

SRAM_TOTAL = 256 * 1024
L_CRIT_MS = 1200.0          # criterio propuesto (50 % de la holgura con NIBP)
L_DEADLINE_MS = 2400.0      # holgura de la cola de datos con presion activa (24 items a 10 items/s)


def analyze(sess, ram_static_b):
    sd = sorted(sess.events_of(EVT_TEST, TEST_SD))
    ram = sorted(sess.events_of(EVT_TEST, TEST_RAM))
    sd_t = np.array([e[0] for e in sd], float)
    sd_max = np.array([e[3][0] / 10.0 for e in sd], float)
    sd_mean = np.array([e[3][1] / 10.0 for e in sd], float)
    sd_n = np.array([e[3][2] for e in sd], float)
    ram_t = np.array([e[0] for e in ram], float)
    ram_used = np.array([e[3][0] * 16 for e in ram], float)
    heap_max = np.array([e[3][1] for e in ram], float)
    min_stack = np.array([e[3][2] for e in ram], float)
    has = sd_n > 0
    i_max = int(np.argmax(np.where(has, sd_max, -1))) if has.any() else None
    summary = dict(
        frames=int(sd_n.sum()),
        windows=int(len(sd)),
        l_max_ms=float(sd_max[i_max]) if i_max is not None else np.nan,
        l_max_t=float(sd_t[i_max]) if i_max is not None else np.nan,
        l_mean_ms=float(np.sum(sd_mean * sd_n) / sd_n.sum()) if sd_n.sum() else np.nan,
        l_ok=bool(i_max is not None and sd_max[i_max] <= L_CRIT_MS),
        saturated=bool(np.any(sd_max >= 3276.7)),
        ram_static_b=int(ram_static_b),
        ram_peak_b=int(ram_used.max()) if len(ram_used) else 0,
        ram_peak_pct=100.0 * ram_used.max() / SRAM_TOTAL if len(ram_used) else np.nan,
        heap_max_b=int(heap_max.max()) if len(heap_max) else 0,
        min_stack_free_b=int(min_stack.min()) if len(min_stack) else 0,
        dropped_ecg=(sess.close or {}).get("dropped_ecg"),
        dropped_prs=(sess.close or {}).get("dropped_prs"),
        close_max_write_ms=(sess.close or {}).get("max_latency_ms"),
    )
    series = dict(sd_t=sd_t, sd_max=sd_max, sd_n=sd_n, ram_t=ram_t, ram_used=ram_used)
    return summary, series
