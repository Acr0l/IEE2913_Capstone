/* Análisis de ECG del BANCO (banco/banco_ecg.c REAL) contra el vector golden del firmware de producción.
 *
 * mcu_ecg_golden.bin/json (make -C tests golden) son las muestras que ecg_analysis.c REAL dejó en la SD y los latidos
 * que informó, sobre un ECG sintético exigente (FC variable, extrasístoles, pausas, 50 Hz, ruido, electrodo suelto,
 * saturación, saltos). Aquí se pasan esas mismas muestras por banco_ecg_sample() y se exige que el banco detecte las
 * mismas ondas R en la misma muestra y publique la misma FC. La única diferencia admitida está junto a los buffers
 * perdidos del vector (0xFFFF en la SD): producción corta ahí el historial de R-R y el banco, que no pierde
 * muestras, no.
 *
 *   make -C tests bancoecg
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
static inline long atomic_and(atomic_t *a, long v) { long o = *a; *a &= v; return o; }
int stub_log_enabled;
int64_t stub_now_ms;

#include "../banco/banco_ecg.c"

#define MAXB 4000

static unsigned read_beats(const char *path, unsigned *idx, unsigned *hr)
{
	FILE *f = fopen(path, "r");
	static char buf[1 << 20];
	size_t n;
	char *p;
	unsigned k = 0;

	if (!f) { perror(path); exit(2); }
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	p = strstr(buf, "\"beats\": [");
	if (!p) { fprintf(stderr, "sin beats\n"); exit(2); }
	p += 10;
	while (k < MAXB && (p = strchr(p, '[')) && p < strstr(buf, "\"true_r\"")) {
		if (sscanf(p, "[%u,%u]", &idx[k], &hr[k]) == 2) { k++; }
		p++;
	}
	return k;
}

int main(int argc, char **argv)
{
	const char *bin = argc > 1 ? argv[1] : "../../Nodo/test/fixtures/mcu_ecg_golden.bin";
	const char *js = argc > 2 ? argv[2] : "../../Nodo/test/fixtures/mcu_ecg_golden.json";
	static unsigned g_idx[MAXB], g_hr[MAXB], b_idx[MAXB], b_hr[MAXB];
	const unsigned ng = read_beats(js, g_idx, g_hr);
	FILE *f = fopen(bin, "rb");
	unsigned nb = 0, i = 0, drops = 0;
	uint8_t le[2];
	static uint8_t near_drop[150000 + 1];

	if (!f) { perror(bin); return 2; }
	banco_ecg_init();
	banco_ecg_reset(true);
	while (fread(le, 1, 2, f) == 2 && i < 150000) {
		const uint16_t s = (uint16_t)(le[0] | (le[1] << 8));

		if (s == 0xFFFF) {            /* buffer perdido en producción: el banco simplemente no ve esas muestras */
			for (int d = -1500; d < 3000; d++) {
				if ((int)i + d >= 0 && (int)i + d <= 150000) { near_drop[i + d] = 1; }
			}
			drops++;
			i++;
			continue;
		}
		uint16_t disp;
		uint8_t mark;

		if (banco_ecg_sample(s & 0x3FFF, (s & 0x8000) != 0, &disp, &mark)) {
			if (nb < MAXB) { b_idx[nb] = i; b_hr[nb] = (unsigned)atomic_get(&pub_bpm); nb++; }
			if (mark != ECG_R_PEAK_WINDOW_SAMPLES) { printf("FALLA: marca R %u\n", mark); return 1; }
		}
		i++;
	}
	fclose(f);

	unsigned same = 0, same_hr = 0, considered = 0, miss = 0, extra = 0;

	for (unsigned a = 0, b = 0; a < ng || b < nb;) {
		if (a < ng && b < nb && g_idx[a] == b_idx[b]) {
			if (!near_drop[g_idx[a]]) {
				considered++;
				same++;
				same_hr += (g_hr[a] == b_hr[b]);
				if (g_hr[a] != b_hr[b] && getenv("V")) { printf("  idx %u: golden %u banco %u\n", g_idx[a], g_hr[a], b_hr[b]); }
			}
			a++; b++;
		} else if (b >= nb || (a < ng && g_idx[a] < b_idx[b])) {
			if (!near_drop[g_idx[a]]) { considered++; miss++; }
			a++;
		} else {
			if (!near_drop[b_idx[b]]) { extra++; }
			b++;
		}
	}
	printf("golden %u latidos, banco %u; fuera de los buffers perdidos (%u): %u iguales, %u faltan, %u sobran, "
	       "FC igual en %u\n", ng, nb, drops, same, miss, extra, same_hr);
	if (miss != 0 || extra != 0 || same_hr != same || same < 600) {
		printf("test_banco_ecg: FALLA\n");
		return 1;
	}
	printf("test_banco_ecg: OK (mismas ondas R y misma FC que ecg_analysis.c)\n");
	return 0;
}
