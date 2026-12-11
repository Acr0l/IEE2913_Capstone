/* Pruebas en el PC de nibp_health (plan, paso 11). Compilar y correr con:  make -C tests
 * Sin Zephyr: solo libc y math. Cada prueba genera la señal de presión de un escenario (sana o con
 * una falla inyectada) y la pasa por el monitor con el mismo ritmo y la misma base de tiempo (idx0 en
 * unidades de 250 Hz, paso 5 entre muestras de 50 Hz) que el firmware. */
#include "../nibp_health.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define FS    50
#define STEP  5U   /* idx0 por muestra de 50 Hz */

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FALLA: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static float frand(void) { return (float)rand() / (float)RAND_MAX; }
static float gauss(void)
{
	const float u = frand() + 1e-9f, v = frand();

	return sqrtf(-2.0f * logf(u)) * cosf(6.2831853f * v);
}

/* Mismos valores iniciales que app_config.h (NIBP_*). */
static const nibp_health_params_t P = {
	.sample_rate_hz = 50, .idx_per_s = 250,
	.win_min_frac = 0.8f, .max_gap_samples = 5,
	.zero_window_mmhg = 3.0f, .zero_floor_mmhg = -3.0f, .frozen_samples = 100, .jump_mmhg = 20.0f, .jump_count = 2,
	.sat_samples = 5, .dc_sat_code = 16000,
	.pump_win_start_s = 1.0f, .pump_win_end_s = 4.0f, .pump_slope_frac = 1.0f / 3.0f,
	.pump_min_dp_mmhg = 10.0f,
	.leak_settle_s = 0.2f, .leak_win_s = 1.0f, .leak_fault_mmhg_s = 3.0f, .leak_dp_frac = 0.8f,
	.vent_ok_mmhg = 15.0f, .vent_win_s = 10.0f, .valve_min_dp_frac = 0.5f, .vent_mono_tol_mmhg = 1.0f,
	.rate_min = 2.0f, .rate_max = 3.0f, .valve_sat_ms = 10000,
	.hist_n = 10, .hist_min = 3,
	.nominal = { .v = { 15.0f, 0.5f, 3.0f, 2.5f, 0.0f, 7.4f } },
};

/* ---- Ventana de regresión ---- */
static void test_win(void)
{
	printf("ventana de regresion\n");
	nibp_win_t w;

	/* Rampa de 12 mmHg/s con ruido, 150 muestras. */
	nibp_win_init(&w, STEP, 5);
	for (int i = 0; i < 150; i++) {
		nibp_win_push(&w, (uint32_t)i * STEP, 20.0f + 12.0f * (float)i / FS + 0.2f * gauss());
	}
	CHECK(nibp_win_ok(&w, 150, 0.8f), "ventana completa debe ser valida");
	float s = nibp_win_slope_per_s(&w, FS);

	CHECK(fabsf(s - 12.0f) < 0.3f, "pendiente 12 mmHg/s, dio %.2f", (double)s);
	CHECK(fabsf(nibp_win_change(&w) - 12.0f * 145.0f / FS) < 1.0f, "cambio entre extremos, dio %.2f",
	      (double)nibp_win_change(&w));

	/* Con huecos chicos (10 % de muestras perdidas, de a una): la pendiente NO se sesga porque el tiempo
	 * sale de idx0, y la ventana sigue valida (>= 80 %). */
	nibp_win_init(&w, STEP, 5);
	int n = 0;

	for (int i = 0; i < 150; i++) {
		if (i % 10 == 5) {
			continue;
		}
		nibp_win_push(&w, (uint32_t)i * STEP, 20.0f + 12.0f * (float)i / FS);
		n++;
	}
	CHECK(nibp_win_ok(&w, 150, 0.8f), "10%% de huecos aislados: valida (%d muestras)", n);
	s = nibp_win_slope_per_s(&w, FS);
	CHECK(fabsf(s - 12.0f) < 0.05f, "huecos aislados no sesgan la pendiente, dio %.3f", (double)s);

	/* Un hueco grande (> max_gap) descarta la ventana. */
	nibp_win_init(&w, STEP, 5);
	for (int i = 0; i < 150; i++) {
		if (i >= 60 && i < 70) {
			continue;   /* 10 muestras seguidas = 200 ms */
		}
		nibp_win_push(&w, (uint32_t)i * STEP, 20.0f + 12.0f * (float)i / FS);
	}
	CHECK(!nibp_win_ok(&w, 150, 0.8f), "hueco de 10 muestras: ventana descartada");

	/* Pocas muestras (< 80 %): descartada. */
	nibp_win_init(&w, STEP, 5);
	for (int i = 0; i < 100; i++) {
		nibp_win_push(&w, (uint32_t)i * STEP, 20.0f);
	}
	CHECK(!nibp_win_ok(&w, 150, 0.8f), "100 de 150 muestras (67 %%): descartada");

	/* Repetida y hacia atras se ignoran. */
	nibp_win_init(&w, STEP, 5);
	nibp_win_push(&w, 100, 1.0f);
	nibp_win_push(&w, 100, 5.0f);
	nibp_win_push(&w, 50, 5.0f);
	CHECK(w.n == 1, "idx repetido/retrocedido ignorado (n=%u)", (unsigned)w.n);

	/* Idx que cruza el desbordamiento de 32 bits. */
	nibp_win_init(&w, STEP, 5);
	for (int i = 0; i < 20; i++) {
		nibp_win_push(&w, 0xFFFFFF00U + (uint32_t)i * STEP, 10.0f + (float)i);
	}
	CHECK(w.n == 20 && !w.gap, "wrap de idx0 de 32 bits sin falsos huecos (n=%u gap=%d)", (unsigned)w.n, w.gap);
}

/* ---- Bomba ---- */
/* Corre la ventana de la bomba; devuelve el estado final. `rate` en mmHg/s (0 = bomba muerta). */
static nibp_mon_status_t run_pump(float rate, float noise, int drop_every, int drop_burst,
				  nibp_fault_info_t *info, nibp_pump_mon_t *mon)
{
	nibp_pump_mon_init(mon, &P, nibp_hist_ref(&(nibp_hist_t){ 0 }, &P, NIBP_M_INFLATE_RATE));
	nibp_mon_status_t st = NIBP_MON_PENDING;

	for (int i = 0; i < FS * 6 && st == NIBP_MON_PENDING; i++) {
		if (drop_every > 0 && (i % drop_every) < drop_burst) {
			continue;
		}
		const float t = (float)i / FS;
		/* Arranque suave: 0,4 s de rampa de velocidad. */
		const float ramp = t < 0.4f ? t * t / 0.8f : t - 0.2f;
		const float p = 5.0f + rate * ramp + noise * gauss();

		st = nibp_pump_mon_feed(mon, (uint32_t)i * STEP, p, info);
	}
	return st;
}

static void test_pump(void)
{
	printf("bomba sin avance\n");
	nibp_fault_info_t info;
	nibp_pump_mon_t m;

	CHECK(run_pump(15.0f, 0.3f, 0, 0, &info, &m) == NIBP_MON_OK, "bomba sana (15 mmHg/s) debe dar OK");
	CHECK(fabsf(m.slope - 15.0f) < 1.0f, "pendiente medida ~15, dio %.2f", (double)m.slope);

	CHECK(run_pump(0.0f, 0.3f, 0, 0, &info, &m) == NIBP_MON_FAULT, "bomba muerta debe fallar");
	CHECK(info.fault == NIBP_FAULT_PUMP_NO_ADVANCE, "tipo de falla");
	CHECK(info.v[0] < 1.0f && info.v[1] < 10.0f, "valores medidos {pend=%.2f, dP=%.2f}", (double)info.v[0],
	      (double)info.v[1]);

	/* Bomba debil pero que avanza: pendiente < 1/3 de la mediana (5) pero dP >= 10 -> NO es falla. */
	CHECK(run_pump(4.0f, 0.3f, 0, 0, &info, &m) == NIBP_MON_OK,
	      "pendiente 4 (< 5) pero dP ~12 >= 10: los dos criterios deben cumplirse, OK");
	/* Pendiente baja Y dP bajo -> falla. */
	CHECK(run_pump(2.0f, 0.3f, 0, 0, &info, &m) == NIBP_MON_FAULT, "2 mmHg/s (dP ~6): falla");

	/* Ruido fuerte sobre una bomba muerta no debe aparentar avance. */
	CHECK(run_pump(0.0f, 1.0f, 0, 0, &info, &m) == NIBP_MON_FAULT, "bomba muerta con ruido de 1 mmHg: falla");

	/* Muestras perdidas aisladas (cada 12, de a una = 8 %): sigue juzgando y sin falso positivo. */
	CHECK(run_pump(15.0f, 0.3f, 12, 1, &info, &m) == NIBP_MON_OK, "8%% de huecos aislados: sigue OK");
	/* Ráfaga de 10 muestras perdidas dentro de la ventana: se DESCARTA (no se juzga). */
	CHECK(run_pump(0.0f, 0.3f, 100, 10, &info, &m) == NIBP_MON_DISCARDED,
	      "rafagas de 200 ms: ventana descartada, ni falla ni OK");

	/* Corte antes de cerrar la ventana (objetivo bajo alcanzado rapido). */
	nibp_pump_mon_init(&m, &P, 15.0f);
	nibp_pump_mon_feed(&m, 0, 5.0f, &info);
	nibp_pump_mon_cut_early(&m);
	CHECK(m.status == NIBP_MON_OK, "cut_early deja la ventana sin juicio (OK)");
	CHECK(nibp_pump_mon_feed(&m, 5000, 5.0f, &info) == NIBP_MON_OK, "tras cut_early no se re-evalua");

	/* La referencia sube con el historial: una bomba que antes daba 30 y ahora da 8 con dP < 10. */
	nibp_pump_mon_init(&m, &P, 30.0f);
	nibp_mon_status_t st = NIBP_MON_PENDING;

	for (int i = 0; i < 300 && st == NIBP_MON_PENDING; i++) {
		st = nibp_pump_mon_feed(&m, (uint32_t)i * STEP, 5.0f + 2.5f * (float)i / FS, &info);
	}
	CHECK(st == NIBP_MON_FAULT, "referencia 30: 2,5 mmHg/s (< 10) con dP bajo falla");
}

/* ---- Fuga ---- */
static nibp_mon_status_t run_leak(float leak, float noise, nibp_fault_info_t *info, nibp_leak_mon_t *m)
{
	nibp_leak_mon_init(m, &P);
	nibp_mon_status_t st = NIBP_MON_PENDING;

	for (int i = 0; i < FS * 3 && st == NIBP_MON_PENDING; i++) {
		const float t = (float)i / FS;
		/* Transitorio de la inercia de la bomba al parar: unos mmHg que decaen en ~0,2 s. */
		const float rebound = 6.0f * expf(-t / 0.07f);
		const float p = 180.0f + rebound - leak * t + noise * gauss();

		st = nibp_leak_mon_feed(m, (uint32_t)i * STEP, p, info);
	}
	return st;
}

static void test_leak(void)
{
	printf("fuga en la retencion\n");
	nibp_fault_info_t info;
	nibp_leak_mon_t m;

	CHECK(run_leak(0.4f, 0.15f, &info, &m) == NIBP_MON_OK, "fuga natural de 0,4 mmHg/s: OK");
	CHECK(fabsf(m.leak_rate - 0.4f) < 0.5f, "fuga medida ~0,4, dio %.2f", (double)m.leak_rate);
	CHECK(run_leak(1.5f, 0.15f, &info, &m) == NIBP_MON_OK, "fuga de 1,5 mmHg/s todavia controlable: OK");
	CHECK(run_leak(6.0f, 0.15f, &info, &m) == NIBP_MON_FAULT, "fuga de 6 mmHg/s: falla");
	CHECK(info.fault == NIBP_FAULT_LEAK && info.v[0] > 4.0f, "valores: fuga=%.2f", (double)info.v[0]);
	CHECK(run_leak(40.0f, 0.15f, &info, &m) == NIBP_MON_FAULT, "tubo desconectado (40 mmHg/s): falla");
	/* El transitorio de 6 mmHg al parar la bomba solo NO debe disparar la falla (se descartan 0,2 s). */
	CHECK(run_leak(0.0f, 0.15f, &info, &m) == NIBP_MON_OK, "el rebote de la bomba no es fuga");
}

/* ---- Válvula no libera ---- */
static nibp_mon_status_t run_vent(float p_open, int kind, nibp_fault_info_t *info, nibp_vent_mon_t *m)
{
	/* kind 0: vaciado normal (exp, tau 1 s); 1: valvula atascada (plana); 2: vaciado lento monotono
	 * (de p_open a p_open-10 en 10 s); 3: presion que oscila sin bajar; 4: la presion SUBE. */
	nibp_vent_mon_init(m, &P, p_open);
	nibp_mon_status_t st = NIBP_MON_PENDING;

	for (int i = 0; i < FS * 14 && st == NIBP_MON_PENDING; i++) {
		const float t = (float)i / FS;
		float p;

		switch (kind) {
		case 0:  p = p_open * expf(-t / 1.0f); break;
		case 1:  p = p_open; break;
		case 2:  p = p_open - 1.0f * t; break;
		case 3:  p = p_open + 4.0f * sinf(2.0f * 3.14159f * t / 3.0f); break;
		default: p = p_open + 1.5f * t; break;
		}
		st = nibp_vent_mon_feed(m, (uint32_t)i * STEP, p + 0.3f * gauss(), info);
	}
	return st;
}

static void test_vent(void)
{
	printf("valvula no libera\n");
	nibp_fault_info_t info;
	nibp_vent_mon_t m;

	CHECK(run_vent(45.0f, 0, &info, &m) == NIBP_MON_OK, "vaciado normal: OK");
	CHECK(m.vent_time_s > 1.0f && m.vent_time_s < 3.0f, "tiempo de vaciado ~1,1 s (45->15 con tau 1), dio %.2f",
	      (double)m.vent_time_s);
	CHECK(run_vent(45.0f, 1, &info, &m) == NIBP_MON_FAULT, "valvula atascada (presion plana): falla");
	CHECK(info.fault == NIBP_FAULT_VALVE_NO_RELEASE, "tipo de falla");
	CHECK(run_vent(45.0f, 2, &info, &m) == NIBP_MON_WARN,
	      "vaciado lento pero monotono: dP < 50%% pero BAJA, solo aviso (los dos criterios)");
	CHECK(run_vent(45.0f, 3, &info, &m) == NIBP_MON_FAULT, "presion oscilante sin bajar: falla");
	CHECK(run_vent(45.0f, 4, &info, &m) == NIBP_MON_FAULT, "presion que sube: falla");
	/* Se evalua recien a los 10 s: antes no hay veredicto. */
	nibp_vent_mon_init(&m, &P, 45.0f);
	for (int i = 0; i < FS * 5; i++) {
		CHECK(nibp_vent_mon_feed(&m, (uint32_t)i * STEP, 45.0f, &info) == NIBP_MON_PENDING,
		      "a los %.1f s todavia pendiente", (double)i / FS);
		if (g_fail) break;
	}
	/* Una sola muestra bajo 15 por ruido no da el vaciado por verificado. */
	nibp_vent_mon_init(&m, &P, 45.0f);
	nibp_vent_mon_feed(&m, 0, 14.0f, &info);
	CHECK(m.status == NIBP_MON_PENDING, "1 muestra bajo el umbral no basta");
}

/* ---- Válvula no regula ---- */
static void test_reg(void)
{
	printf("valvula no regula\n");
	nibp_fault_info_t info;
	nibp_reg_mon_t m;
	nibp_mon_status_t st = NIBP_MON_OK;

	/* Duty saturado en el maximo y la presion cae a 8 mmHg/s: tras 10 s falla. */
	nibp_reg_mon_init(&m, &P);
	for (int s = 0; s < 12; s++) {
		st = nibp_reg_mon_update(&m, true, 8.0f, false, true, 1000, &info);
		if (st == NIBP_MON_FAULT) {
			CHECK(s == 9, "falla justo a los 10 s de saturacion (s=%d)", s);
			break;
		}
		CHECK(st == NIBP_MON_WARN, "mientras acumula es aviso");
	}
	CHECK(st == NIBP_MON_FAULT && info.fault == NIBP_FAULT_VALVE_NO_REGULATE, "falla de regulacion");

	/* Duty en el minimo y la presion no baja (0,5 mmHg/s): falla. */
	nibp_reg_mon_init(&m, &P);
	for (int s = 0; s < 12 && st != NIBP_MON_FAULT; s++) {
		st = nibp_reg_mon_update(&m, true, 0.5f, true, false, 1000, &info);
	}
	CHECK(st == NIBP_MON_FAULT, "duty minimo con tasa 0,5: falla");

	/* Tasa fuera de banda pero el duty NO esta saturado: el lazo todavia corrige, no cuenta. */
	nibp_reg_mon_init(&m, &P);
	st = NIBP_MON_OK;
	for (int s = 0; s < 60; s++) {
		st = nibp_reg_mon_update(&m, true, 8.0f, false, false, 1000, &info);
		CHECK(st == NIBP_MON_OK, "duty libre: nunca falla");
		if (g_fail) break;
	}

	/* Duty en el maximo pero tasa BAJA (<3): saturado en el sentido que no importa, no cuenta. */
	nibp_reg_mon_init(&m, &P);
	for (int s = 0; s < 30; s++) {
		st = nibp_reg_mon_update(&m, true, 2.5f, false, true, 1000, &info);
		CHECK(st == NIBP_MON_OK, "maximo con tasa en banda: OK");
		if (g_fail) break;
	}

	/* La tasa vuelve a la banda antes de los 10 s: el contador se reinicia. */
	nibp_reg_mon_init(&m, &P);
	for (int s = 0; s < 9; s++) {
		nibp_reg_mon_update(&m, true, 8.0f, false, true, 1000, &info);
	}
	nibp_reg_mon_update(&m, true, 2.5f, false, true, 1000, &info);
	CHECK(m.sat_ms == 0, "reinicio al volver a banda");
	CHECK(nibp_reg_mon_update(&m, true, 8.0f, false, true, 1000, &info) == NIBP_MON_WARN,
	      "empieza de cero");
	/* Tasa no valida (ventana de 3 s sin llenar): no cuenta. */
	nibp_reg_mon_init(&m, &P);
	CHECK(nibp_reg_mon_update(&m, false, 99.0f, false, true, 20000, &info) == NIBP_MON_OK,
	      "sin tasa valida no se juzga");
}

/* ---- Salud del sensor ---- */
static void test_sensor(void)
{
	printf("salud del sensor\n");
	nibp_fault_info_t info;
	nibp_sensor_mon_t m;
	nibp_fault_t f = NIBP_FAULT_NONE;

	/* Cero. */
	CHECK(nibp_health_check_zero(&P, 1.5f, &info) == NIBP_FAULT_NONE, "cero +1,5 sano");
	CHECK(nibp_health_check_zero(&P, -2.9f, &info) == NIBP_FAULT_NONE, "cero -2,9 sano");
	CHECK(nibp_health_check_zero(&P, 3.5f, &info) == NIBP_FAULT_SENSOR_ZERO, "cero +3,5 falla");
	CHECK(nibp_health_check_zero(&P, -8.0f, &info) == NIBP_FAULT_SENSOR_ZERO, "cero -8 falla");
	CHECK(nibp_health_check_zero(&P, NAN, &info) == NIBP_FAULT_SENSOR_ZERO, "cero NaN falla");

	/* Sin armar no juzga nada. */
	nibp_sensor_mon_init(&m, &P);
	for (int i = 0; i < 500; i++) {
		f = nibp_sensor_mon_feed(&m, 5000, 8000, 50.0f, true, &info);
	}
	CHECK(f == NIBP_FAULT_NONE, "sin armar no hay falla de congelamiento");

	/* Congelado: DC y AC iguales 100 muestras. */
	nibp_sensor_mon_arm(&m);
	int n_frozen = 0;

	f = NIBP_FAULT_NONE;
	for (int i = 0; i < 300 && f == NIBP_FAULT_NONE; i++, n_frozen++) {
		f = nibp_sensor_mon_feed(&m, 5000, 8000, 50.0f, true, &info);
	}
	CHECK(f == NIBP_FAULT_SENSOR_FROZEN, "senal congelada detectada");
	CHECK(n_frozen == 101, "tras 100 repeticiones (la 1a no cuenta), n=%d", n_frozen);

	/* DC quieta pero AC viva: NO es congelamiento (presion constante con transductor sano). */
	nibp_sensor_mon_arm(&m);
	f = NIBP_FAULT_NONE;
	for (int i = 0; i < 1000; i++) {
		f = nibp_sensor_mon_feed(&m, 5000, (uint16_t)(8000 + (i % 7)), 50.0f, true, &info);
		if (f != NIBP_FAULT_NONE) break;
	}
	CHECK(f == NIBP_FAULT_NONE, "DC constante con AC viva es sano");

	/* Saturacion. */
	nibp_sensor_mon_arm(&m);
	f = NIBP_FAULT_NONE;
	for (int i = 0; i < 4; i++) {
		f = nibp_sensor_mon_feed(&m, 16100, (uint16_t)(8000 + i), 270.0f, true, &info);
	}
	CHECK(f == NIBP_FAULT_NONE, "4 muestras saturadas todavia no");
	f = nibp_sensor_mon_feed(&m, 16100, 8004, 270.0f, true, &info);
	CHECK(f == NIBP_FAULT_SENSOR_SATURATED, "5 muestras saturadas: falla");
	/* Un pico saturado aislado no cuenta. */
	nibp_sensor_mon_arm(&m);
	f = NIBP_FAULT_NONE;
	for (int i = 0; i < 100; i++) {
		f = nibp_sensor_mon_feed(&m, (uint16_t)((i % 3 == 0) ? 16100 : 9000 + i), (uint16_t)(8000 + i),
					 100.0f, true, &info);
		if (f != NIBP_FAULT_NONE) break;
	}
	CHECK(f == NIBP_FAULT_NONE, "picos aislados no son saturacion");

	/* Saltos imposibles: 2 saltos de 25 mmHg entre muestras de 20 ms. */
	nibp_sensor_mon_arm(&m);
	nibp_sensor_mon_feed(&m, 5000, 8000, 100.0f, true, &info);
	f = nibp_sensor_mon_feed(&m, 5100, 8001, 125.0f, true, &info);
	CHECK(f == NIBP_FAULT_NONE, "un salto aislado todavia no (jump_count = 2)");
	f = nibp_sensor_mon_feed(&m, 5200, 8002, 100.0f, true, &info);
	CHECK(f == NIBP_FAULT_SENSOR_JUMP, "segundo salto: falla");
	/* Tras un hueco de idx0 el cambio no se compara. */
	nibp_sensor_mon_arm(&m);
	nibp_sensor_mon_feed(&m, 5000, 8000, 100.0f, true, &info);
	f = nibp_sensor_mon_feed(&m, 5100, 8001, 140.0f, false, &info);
	f = nibp_sensor_mon_feed(&m, 5200, 8002, 100.0f, false, &info);
	CHECK(f == NIBP_FAULT_NONE, "tras un hueco no se juzga el salto");
	/* Una rampa normal de inflado (1,2 mmHg por muestra) no son saltos. */
	nibp_sensor_mon_arm(&m);
	f = NIBP_FAULT_NONE;
	for (int i = 0; i < 200; i++) {
		f = nibp_sensor_mon_feed(&m, (uint16_t)(3000 + 40 * i), (uint16_t)(8000 + (i & 3)),
					 10.0f + 1.2f * (float)i, true, &info);
		if (f != NIBP_FAULT_NONE) break;
	}
	CHECK(f == NIBP_FAULT_NONE, "rampa normal de inflado no dispara saltos");
}

/* ---- Historial ---- */
static void test_hist(void)
{
	printf("memoria entre ciclos\n");
	nibp_hist_t h;
	nibp_cycle_metrics_t m;

	nibp_hist_reset(&h);
	CHECK(nibp_hist_ref(&h, &P, NIBP_M_INFLATE_RATE) == 15.0f, "sin historial: nominal");
	CHECK(isnan(nibp_hist_median(&h, NIBP_M_INFLATE_RATE)), "mediana vacia = NAN");

	const float rates[] = { 14.0f, 16.0f, 100.0f };   /* un atipico no mueve la mediana */

	for (int i = 0; i < 3; i++) {
		nibp_metrics_clear(&m);
		m.v[NIBP_M_INFLATE_RATE] = rates[i];
		nibp_hist_add(&h, &P, &m);
		if (i < 2) {
			CHECK(nibp_hist_ref(&h, &P, NIBP_M_INFLATE_RATE) == 15.0f,
			      "con %d ciclos (< hist_min) sigue el nominal", i + 1);
		}
	}
	CHECK(nibp_hist_ref(&h, &P, NIBP_M_INFLATE_RATE) == 16.0f, "con 3 ciclos: mediana (16), no el nominal");

	/* NAN se ignora y no cuenta. */
	CHECK(nibp_hist_count(&h, NIBP_M_LEAK) == 0, "metrica nunca medida: 0");
	nibp_metrics_clear(&m);
	m.v[NIBP_M_LEAK] = 0.3f;
	nibp_hist_add(&h, &P, &m);
	CHECK(nibp_hist_count(&h, NIBP_M_LEAK) == 1, "una fuga medida");
	CHECK(nibp_hist_ref(&h, &P, NIBP_M_LEAK) == 0.5f, "1 < hist_min: nominal de la fuga");

	/* Anillo: hist_n = 10; tras 25 ciclos solo quedan los ultimos 10. */
	nibp_hist_reset(&h);
	for (int i = 0; i < 25; i++) {
		nibp_metrics_clear(&m);
		m.v[NIBP_M_INFLATE_RATE] = (float)i;
		nibp_hist_add(&h, &P, &m);
	}
	CHECK(h.n == 10, "el historial se acota a hist_n (n=%u)", (unsigned)h.n);
	CHECK(nibp_hist_median(&h, NIBP_M_INFLATE_RATE) == 19.5f, "mediana de 15..24 = 19,5, dio %.2f",
	      (double)nibp_hist_median(&h, NIBP_M_INFLATE_RATE));
}

int main(void)
{
	srand(12345);
	test_win();
	test_pump();
	test_leak();
	test_vent();
	test_reg();
	test_sensor();
	test_hist();
	if (g_fail == 0) {
		printf("test_nibp_health: TODO OK\n");
		return 0;
	}
	printf("test_nibp_health: %d FALLAS\n", g_fail);
	return 1;
}
