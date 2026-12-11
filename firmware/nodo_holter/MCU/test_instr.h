#ifndef TEST_INSTR_H_
#define TEST_INSTR_H_

#include <stdint.h>

/* ============================================================================
 *  test_instr.h — Instrumentación del BUILD DE PRUEBA (solo con CONFIG_HOLTER_TEST=y; fragmento
 *  holter_test.conf). Protocolo y análisis: PROTOCOLO_VALIDACION.md (§3, §4, §6 y §8).
 *
 *  Graba en el propio archivo .BIN de la sesión (no por serial: el Holter va a batería y sin USB) un evento
 *  SDF_EVT_TEST (sd_format.h) cada TEST_INSTR_PERIOD_MS:
 *      code 0  latencia de escritura de la SD en la ventana: máx, media (0,1 ms) y tramas medidas
 *      code 1  RAM ocupada pico (16 B), heap máximo asignado (B) y la menor pila libre entre todos los hilos (B)
 *  y code 2 (marca de build de prueba): periodo de presión (s), versión de la instrumentación y RAM estática
 *  (16 B), en CADA tick de la sesión (redundante a propósito: una sola copia podría caer antes de que la SD
 *  acepte eventos). El pipeline (python/validacion) avisa si un .BIN no la trae.
 *
 *  Con CONFIG_HOLTER_TEST=n todo son macros vacías: el firmware de producción no lleva ni una instrucción de esto.
 * ============================================================================ */

#define TEST_INSTR_VERSION    1
#define TEST_INSTR_PERIOD_MS  10000

#ifdef CONFIG_HOLTER_TEST

/* Arranca el trabajo periódico (workqueue del sistema). Una vez, desde main(). */
void test_instr_init(void);

/* Una trama de la SD quedó escrita (lo llama el hilo SD). type = SDF_TYPE_*; lat_cyc = ciclos de
 * k_cycle_get_32() desde que se encoló el ítem que la completó. */
void test_instr_sd_frame(uint8_t type, uint32_t lat_cyc);

#else

#define test_instr_init()             do { } while (0)
#define test_instr_sd_frame(...)      do { } while (0)

#endif /* CONFIG_HOLTER_TEST */

#endif /* TEST_INSTR_H_ */
