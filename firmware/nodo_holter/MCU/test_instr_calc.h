#ifndef TEST_INSTR_CALC_H_
#define TEST_INSTR_CALC_H_

#include <stdint.h>
#include <stdbool.h>

/* ============================================================================
 *  test_instr_calc.h — Cálculos PUROS de la instrumentación de prueba (test_instr.c).
 *
 *  C puro, sin Zephyr: lo prueba tests/test_instr.c en el PC. Ver PROTOCOLO_VALIDACION.md §3, §4 y §6.
 *
 *  - Ventana de latencia de la SD: máximo, suma y cantidad de tramas en una ventana (10 s). La latencia de UNA
 *    trama es L_SD = t(fs_write retornó 512) - t(se encoló el ítem que completó la trama), en microsegundos.
 *  - RAM ocupada pico: estática - pila nunca usada (todos los hilos) - pila de interrupciones nunca usada - heap
 *    nunca usado.
 *  - Codificación en los i16 de un evento de la SD (saturada, nunca da la vuelta).
 * ============================================================================ */

#define TI_I16_MAX 32767

typedef struct {
	uint32_t n;        /* tramas medidas en la ventana */
	uint32_t max_us;
	uint64_t sum_us;
} ti_lat_window_t;

static inline void ti_lat_reset(ti_lat_window_t *w)
{
	w->n = 0;
	w->max_us = 0;
	w->sum_us = 0;
}

static inline void ti_lat_add(ti_lat_window_t *w, uint32_t us)
{
	w->n++;
	w->sum_us += us;
	if (us > w->max_us) {
		w->max_us = us;
	}
}

/* Valor >= 0 a i16 con saturación en TI_I16_MAX. */
static inline int16_t ti_sat_i16(uint64_t v)
{
	return (int16_t)((v > (uint64_t)TI_I16_MAX) ? TI_I16_MAX : v);
}

/* Microsegundos a unidades de 0,1 ms redondeando (lo que va en el evento). */
static inline int16_t ti_us_to_100us(uint64_t us)
{
	return ti_sat_i16((us + 50U) / 100U);
}

/* Campos del evento SDF_EVT_TEST code 0 (SD): máx (0,1 ms), media (0,1 ms), tramas. */
static inline void ti_lat_encode(const ti_lat_window_t *w, int16_t v[3])
{
	v[0] = ti_us_to_100us(w->max_us);
	v[1] = (w->n > 0U) ? ti_us_to_100us(w->sum_us / w->n) : 0;
	v[2] = ti_sat_i16(w->n);
}

/* RAM ocupada pico (bytes). Nunca negativa: si los descuentos superaran a la estática (no debería) da 0. */
static inline uint32_t ti_ram_used(uint32_t ram_static, uint32_t stacks_unused, uint32_t isr_unused,
				   uint32_t heap_total, uint32_t heap_max_alloc)
{
	const uint64_t heap_unused = (heap_max_alloc < heap_total) ? (uint64_t)(heap_total - heap_max_alloc) : 0U;
	const uint64_t sub = (uint64_t)stacks_unused + isr_unused + heap_unused;

	return (sub >= ram_static) ? 0U : (uint32_t)(ram_static - sub);
}

/* Bytes a unidades de 16 B redondeando hacia arriba (cabe hasta 512 KB en un i16). */
static inline int16_t ti_bytes_to_16b(uint32_t bytes)
{
	return ti_sat_i16(((uint64_t)bytes + 15U) / 16U);
}

#endif /* TEST_INSTR_CALC_H_ */
