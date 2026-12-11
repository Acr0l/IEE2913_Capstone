// Prueba en el PC de la detección de huecos del ECG (src/ecg_gap.h).
//   g++ -std=c++11 -Wall -Wextra -I../src -o /tmp/test_ecg_gap test_ecg_gap.cpp && /tmp/test_ecg_gap
#include <cstdio>
#include "ecg_gap.h"

static int fails = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("  FALLA: %s\n", msg); fails++; } else printf("  ok: %s\n", msg); } while (0)

int main() {
    printf("contador del Nodo (32 bits)\n");
    CHECK(!ecg_node_seq_gap(0, 1),   "primer paquete (last=0): sin hueco");
    CHECK(!ecg_node_seq_gap(7, 8),   "consecutivo: sin hueco");
    CHECK(ecg_node_seq_gap(7, 9),    "salto de 1 paquete: hueco");
    CHECK(ecg_node_seq_gap(7, 20),   "salto grande: hueco");

    printf("contador del Holter (16 bits, módulo 65536)\n");
    CHECK(!ecg_mcu_seq_gap(false, 0, 123), "sin paquete previo con contador: sin hueco");
    CHECK(!ecg_mcu_seq_gap(true, 41, 42),  "consecutivo: sin hueco");
    CHECK(ecg_mcu_seq_gap(true, 41, 43),   "se perdió 1 paquete en el aire: hueco");
    CHECK(ecg_mcu_seq_gap(true, 41, 41),   "paquete repetido: hueco");
    CHECK(!ecg_mcu_seq_gap(true, 65535, 0), "vuelta de 65535 a 0: sin hueco");
    CHECK(ecg_mcu_seq_gap(true, 65534, 0),  "65534 -> 0: hueco (faltó el 65535)");
    CHECK(ecg_mcu_seq_gap(true, 100, 99),   "retroceso (reinicio del Holter): hueco");
    // El salto del Holter por 'packet_break' (buffer descartado) es de +2 respecto del anterior.
    CHECK(ecg_mcu_seq_gap(true, 2, 4),      "salto +2 (buffer descartado en el Holter): hueco");

    printf(fails ? "ecg_gap: %d FALLAS\n" : "ecg_gap: OK\n", fails);
    return fails ? 1 : 0;
}
