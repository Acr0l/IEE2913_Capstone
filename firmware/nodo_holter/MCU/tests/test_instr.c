/* Prueba en el PC de los cálculos puros de la instrumentación de prueba (test_instr_calc.h):
 * ventana de latencia, codificación en los i16 del evento SDF_EVT_TEST y fórmula de la RAM ocupada.
 *   make -C tests instr */
#include "../test_instr_calc.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
	ti_lat_window_t w;
	int16_t v[3];

	/* Ventana vacía: todo en 0. */
	ti_lat_reset(&w);
	ti_lat_encode(&w, v);
	assert(v[0] == 0 && v[1] == 0 && v[2] == 0);

	/* 3 tramas: 4,0 ms, 12,34 ms y 310,0 ms -> máx 3100 (0,1 ms), media 108,78 ms -> 1088, n = 3. */
	ti_lat_add(&w, 4000);
	ti_lat_add(&w, 12340);
	ti_lat_add(&w, 310000);
	ti_lat_encode(&w, v);
	assert(v[0] == 3100 && v[1] == 1088 && v[2] == 3);

	/* El máximo de los máximos de cada ventana es el máximo global (lo que necesita el criterio de 1,2 s). */
	ti_lat_window_t a, b;

	ti_lat_reset(&a);
	ti_lat_reset(&b);
	ti_lat_add(&a, 500);
	ti_lat_add(&b, 900);
	ti_lat_add(&b, 100);
	assert((a.max_us > b.max_us ? a.max_us : b.max_us) == 900);

	/* Redondeo a 0,1 ms y saturación (más de 3,2767 s satura en 32767, nunca da la vuelta a negativo). */
	assert(ti_us_to_100us(49) == 0 && ti_us_to_100us(50) == 1 && ti_us_to_100us(149) == 1);
	assert(ti_us_to_100us(3276700) == 32767 && ti_us_to_100us(10000000) == 32767);
	assert(ti_sat_i16(100000) == 32767);

	/* RAM: estática 120 000 B; pila nunca usada 20 000 B; ISR nunca usada 1 500 B; heap 8 192 B con máximo 3 000 B
	 * -> 120000 - 20000 - 1500 - 5192 = 93 308 B. */
	assert(ti_ram_used(120000, 20000, 1500, 8192, 3000) == 93308);
	/* Sin heap (total 0): no descuenta nada por heap. */
	assert(ti_ram_used(120000, 20000, 1500, 0, 0) == 98500);
	/* Datos inconsistentes (descuentos > estática): 0, nunca un número enorme por desborde. */
	assert(ti_ram_used(1000, 2000, 0, 0, 0) == 0);
	/* heap_max > total (no debería pasar): no resta heap. */
	assert(ti_ram_used(5000, 0, 0, 100, 200) == 5000);

	/* Bytes -> unidades de 16 B hacia arriba; 256 KB = 16 384 cabe en un i16. */
	assert(ti_bytes_to_16b(0) == 0 && ti_bytes_to_16b(1) == 1 && ti_bytes_to_16b(16) == 1 && ti_bytes_to_16b(17) == 2);
	assert(ti_bytes_to_16b(93308) == 5832);
	assert(ti_bytes_to_16b(262144) == 16384);

	printf("test_instr: OK\n");
	return 0;
}
