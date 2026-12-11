/* Pruebas en el PC de nibp_sched (plan, paso 10). Compilar y correr con:  make -C tests
 * Sin Zephyr: solo libc. */
#include "../nibp_sched.h"
#include "../rtc_datetime.h"

#include <stdio.h>

static int g_fail;
#define CHECK(cond, ...) do { if (!(cond)) { g_fail++; printf("  FALLA: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const nibp_sched_cfg_t CFG = {
	.day_start_hour = 7, .day_end_hour = 23, .day_period_min = 30, .night_period_min = 60,
};

static uint32_t at(uint16_t y, uint8_t mo, uint8_t d, uint8_t h, uint8_t mi, uint8_t s)
{
	const rtc_datetime_t dt = { y, mo, d, h, mi, s };

	return rtc_datetime_to_epoch(&dt);
}

static uint32_t sod(uint32_t e) { return e % 86400U; }

static void test_cfg(void)
{
	printf("cfg y slots por dia\n");
	CHECK(nibp_sched_cfg_valid(&CFG), "la config del plan debe ser valida");
	CHECK(nibp_sched_slots_per_day(&CFG) == 40, "PRS-6: 40 slots/dia, dio %u",
	      (unsigned)nibp_sched_slots_per_day(&CFG));

	nibp_sched_cfg_t bad = CFG;

	bad.day_period_min = 45;
	CHECK(!nibp_sched_cfg_valid(&bad), "45 min no divide a la hora");
	bad = CFG;
	bad.day_start_hour = 23;
	CHECK(!nibp_sched_cfg_valid(&bad), "inicio >= fin");
	CHECK(!nibp_sched_cfg_valid(NULL), "NULL");
}

static void test_enumerate_day(void)
{
	printf("enumeracion de un dia completo\n");
	/* Cuenta los slots en [00:00, 24:00) de un dia cualquiera: 32 diurnos + 8 nocturnos. */
	const uint32_t d0 = at(2026, 10, 17, 0, 0, 0);
	uint32_t n = 0, nday = 0, nnight = 0;
	uint32_t s = d0;   /* 00:00 es slot (noche) */
	uint32_t first_day = 0, last_day = 0;

	while (s < d0 + 86400U) {
		n++;
		if (nibp_sched_is_day(&CFG, s)) {
			nday++;
			if (first_day == 0) first_day = s;
			last_day = s;
		} else {
			nnight++;
		}
		const uint32_t nx = nibp_sched_next_slot(&CFG, s);

		CHECK(nx > s, "next debe avanzar");
		CHECK(nibp_sched_prev_slot(&CFG, s) == s, "un slot es su propio prev");
		s = nx;
	}
	CHECK(n == 40, "40 slots, hubo %u", (unsigned)n);
	CHECK(nday == 32 && nnight == 8, "32 dia + 8 noche, hubo %u + %u", (unsigned)nday, (unsigned)nnight);
	CHECK(sod(first_day) == 7U * 3600U, "primer slot diurno 07:00");
	CHECK(sod(last_day) == 22U * 3600U + 30U * 60U, "ultimo slot diurno 22:30");
}

static void test_boundaries(void)
{
	printf("fronteras de regimen (23:00 y 07:00)\n");
	/* 22:30 -> 23:00 (primer slot nocturno), 23:00 -> 00:00 (60 min). */
	uint32_t t = at(2026, 10, 17, 22, 30, 0);

	CHECK(sod(nibp_sched_next_slot(&CFG, t)) == 23U * 3600U, "22:30 -> 23:00");
	t = at(2026, 10, 17, 22, 59, 59);
	CHECK(sod(nibp_sched_next_slot(&CFG, t)) == 23U * 3600U, "22:59:59 -> 23:00");
	CHECK(sod(nibp_sched_prev_slot(&CFG, t)) == 22U * 3600U + 1800U, "prev(22:59:59) = 22:30");
	t = at(2026, 10, 17, 23, 0, 0);
	CHECK(!nibp_sched_is_day(&CFG, t), "23:00 es noche");
	CHECK(sod(nibp_sched_next_slot(&CFG, t)) == 0U, "23:00 -> 00:00 (60 min)");
	t = at(2026, 10, 17, 23, 29, 0);
	CHECK(sod(nibp_sched_prev_slot(&CFG, t)) == 23U * 3600U, "prev(23:29) = 23:00, no 23:00 +30");
	CHECK(sod(nibp_sched_next_slot(&CFG, t)) == 0U, "next(23:29) = 00:00, no 23:30");
	t = at(2026, 10, 17, 6, 0, 0);
	CHECK(sod(nibp_sched_next_slot(&CFG, t)) == 7U * 3600U, "06:00 -> 07:00");
	t = at(2026, 10, 17, 6, 40, 0);
	CHECK(sod(nibp_sched_prev_slot(&CFG, t)) == 6U * 3600U, "prev(06:40) = 06:00");
	t = at(2026, 10, 17, 7, 0, 0);
	CHECK(nibp_sched_is_day(&CFG, t), "07:00 es dia");
	CHECK(sod(nibp_sched_next_slot(&CFG, t)) == 7U * 3600U + 1800U, "07:00 -> 07:30");
	/* Cambio de dia. */
	t = at(2026, 10, 31, 23, 30, 0);
	CHECK(nibp_sched_next_slot(&CFG, t) == at(2026, 11, 1, 0, 0, 0), "23:30 -> 00:00 del dia siguiente");
}

static void test_every_second(void)
{
	printf("consistencia segundo a segundo\n");
	const uint32_t d0 = at(2027, 2, 28, 0, 0, 0);   /* con cambio de mes */
	int bad = 0;

	for (uint32_t t = d0; t < d0 + 2U * 86400U; t++) {
		const uint32_t p = nibp_sched_prev_slot(&CFG, t);
		const uint32_t n = nibp_sched_next_slot(&CFG, t);

		if (!(p <= t && t < n)) { bad++; }
		if (nibp_sched_prev_slot(&CFG, p) != p) { bad++; }
		if (nibp_sched_next_slot(&CFG, p) != n) { bad++; }
		/* Separacion entre slots segun el regimen del PRIMERO. */
		const uint32_t gap = n - p;

		if (nibp_sched_is_day(&CFG, p)) {
			if (gap != 1800U && sod(n) != 23U * 3600U) { bad++; }
		} else {
			if (gap != 3600U) { bad++; }
		}
	}
	CHECK(bad == 0, "%d inconsistencias en 2 dias", bad);
}


/* ------------------------------------------------------------------------------------------------
 *  Planificador (nibp_sched_state_t / nibp_sched_poll)
 * ------------------------------------------------------------------------------------------------ */
static const nibp_sched_policy_t POL = {
	.start_delay_s = 60, .retry_delay_s = 120, .late_max_s = 120, .unsynced_period_s = 1800,
};

typedef struct { uint32_t n_start, n_slot, n_retry; uint32_t first_start; } counts_t;

/* Recorre [from, to] de a `step` s y cuenta lo que entrega el poll. `on_run` (opcional) se llama en
 * cada evento. */
static counts_t run_span(nibp_sched_state_t *st, uint32_t from, uint32_t to, uint32_t step,
			 void (*on_run)(nibp_sched_state_t *, nibp_sched_run_t, uint32_t))
{
	counts_t c = { 0 };

	for (uint32_t t = from; t <= to; t += step) {
		const nibp_sched_run_t r = nibp_sched_poll(st, &CFG, &POL, t);

		if (r == NIBP_SCHED_RUN_START) { if (c.n_start == 0) c.first_start = t; c.n_start++; }
		if (r == NIBP_SCHED_RUN_SLOT) { c.n_slot++; }
		if (r == NIBP_SCHED_RUN_RETRY) { c.n_retry++; }
		if (r != NIBP_SCHED_NONE && on_run != NULL) { on_run(st, r, t); }
	}
	return c;
}

static void test_policy(void)
{
	printf("politica\n");
	CHECK(nibp_sched_policy_valid(&POL), "politica valida");
	nibp_sched_policy_t bad = POL;

	bad.unsynced_period_s = 0;
	CHECK(!nibp_sched_policy_valid(&bad), "periodo sin hora 0");
	bad = POL;
	bad.late_max_s = 0;
	CHECK(!nibp_sched_policy_valid(&bad), "late_max 0");
	CHECK(!nibp_sched_policy_valid(NULL), "NULL");
}

static void test_start_and_first_slot(void)
{
	printf("arranque a los 60 s y slot dentro de la ventana de arranque\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 6, 59, 30);   /* el slot de las 07:00 vence a los 30 s */

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, t0) == t0 + 60U, "primer evento = arranque");
	const counts_t c = run_span(&st, t0, t0 + 3U * 3600U, 1, NULL);

	CHECK(c.n_start == 1 && c.first_start == t0 + 60U, "arranque una vez a +60 s (fue %u en %u)",
	      (unsigned)c.n_start, (unsigned)(c.first_start - t0));
	CHECK(st.n_skipped == 1, "el slot de las 07:00 (dentro de los 60 s) se omite: %u", (unsigned)st.n_skipped);
	/* 07:30, 08:00, 08:30, 09:00, 09:30 (t0 + 3 h = 09:59:30 -> tambien 09:30 y 10:00? no: 09:59:30). */
	CHECK(c.n_slot == 5, "5 slots tras el arranque hasta 09:59:30, hubo %u", (unsigned)c.n_slot);
	CHECK(c.n_retry == 0, "sin reintentos");
}

static void test_start_at_exact_slot(void)
{
	printf("sesion que inicia justo en un slot\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 7, 0, 0);

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	const counts_t c = run_span(&st, t0, t0 + 1800U, 1, NULL);

	CHECK(c.n_start == 1, "arranque");
	CHECK(c.n_slot == 1, "solo el slot de las 07:30, hubo %u", (unsigned)c.n_slot);
	CHECK(st.n_skipped == 0, "nada omitido");
}

static void test_full_day_count(void)
{
	printf("24 h de sesion: 40 slots + 1 arranque\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 0, 0, 10);

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	const counts_t c = run_span(&st, t0, t0 + 86400U, 1, NULL);

	CHECK(c.n_start == 1, "1 arranque");
	CHECK(c.n_slot == 40, "PRS-6: 40 slots en 24 h, hubo %u", (unsigned)c.n_slot);
	CHECK(st.n_skipped == 0, "sin omitidos");
}

static void test_poll_granularity(void)
{
	printf("el poll no necesita caer en el segundo exacto\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 0, 0, 10);

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	/* Cada 7 s: los slots llegan con hasta 6 s de atraso (< late_max). */
	const counts_t c = run_span(&st, t0, t0 + 86400U, 7, NULL);

	CHECK(c.n_slot == 40 && c.n_start == 1, "40 slots con poll cada 7 s, hubo %u", (unsigned)c.n_slot);
	CHECK(st.n_skipped == 0, "sin omitidos");
}

static void test_late_slots(void)
{
	printf("slots atrasados: se ejecutan hasta late_max y despues se omiten\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 9, 0, 0);

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	(void)run_span(&st, t0, t0 + 120U, 1, NULL);   /* consume el arranque */

	/* 09:29:00 -> 09:31:00: 60 s de atraso sobre el slot de las 09:30: se ejecuta. */
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 9, 29, 0)) == NIBP_SCHED_NONE, "09:29 nada");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 9, 31, 0)) == NIBP_SCHED_RUN_SLOT,
	      "60 s tarde: se ejecuta");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 9, 31, 1)) == NIBP_SCHED_NONE, "una sola vez");

	/* 09:59:00 -> 10:05:00: 5 min de atraso sobre las 10:00: se omite, no se recupera. */
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 9, 59, 0)) == NIBP_SCHED_NONE, "09:59 nada");
	const uint32_t skipped0 = st.n_skipped;

	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 10, 5, 0)) == NIBP_SCHED_NONE,
	      "5 min tarde: se omite");
	CHECK(st.n_skipped == skipped0 + 1, "contado como omitido");
	/* Varios slots vencidos de golpe (hilo detenido 2 h): ninguno en rafaga, solo el ultimo si cabe. */
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 12, 20, 0)) == NIBP_SCHED_NONE,
	      "2 h despues: 12:00 esta 20 min atrasado, se omite");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 12, 20, 1)) == NIBP_SCHED_NONE, "sin rafaga");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 12, 30, 0)) == NIBP_SCHED_RUN_SLOT,
	      "12:30 vuelve a ejecutar");
}

static void test_retry(void)
{
	printf("reintento unico, solo de dia\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 7, 10, 0);

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	(void)run_span(&st, t0, t0 + 120U, 1, NULL);

	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 7, 30, 0)) == NIBP_SCHED_RUN_SLOT, "slot 07:30");
	const uint32_t t_end = at(2026, 10, 17, 7, 31, 10);   /* el ciclo termino invalido */

	CHECK(nibp_sched_request_retry(&st, &CFG, &POL, t_end), "reintento aceptado de dia");
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, t_end) == t_end + 120U, "proximo evento = reintento");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, t_end + 119U) == NIBP_SCHED_NONE, "antes de 2 min nada");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, t_end + 120U) == NIBP_SCHED_RUN_RETRY, "a los 2 min reintenta");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, t_end + 121U) == NIBP_SCHED_NONE, "una sola vez");
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, t_end + 121U) == at(2026, 10, 17, 8, 0, 0),
	      "luego, el slot siguiente");

	/* Nocturno: no se acepta. */
	CHECK(!nibp_sched_request_retry(&st, &CFG, &POL, at(2026, 10, 17, 23, 5, 0)), "23:05 no reintenta");
	CHECK(!nibp_sched_request_retry(&st, &CFG, &POL, at(2026, 10, 17, 3, 5, 0)), "03:05 no reintenta");

	/* Pedido a las 22:59:30: vence a las 23:01:30, ya de noche -> se descarta. */
	nibp_sched_begin(&st, &CFG, &POL, at(2026, 10, 17, 22, 0, 0), true);
	(void)run_span(&st, at(2026, 10, 17, 22, 0, 0), at(2026, 10, 17, 22, 5, 0), 1, NULL);
	CHECK(nibp_sched_request_retry(&st, &CFG, &POL, at(2026, 10, 17, 22, 59, 30)), "22:59:30 es de dia");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 23, 0, 0)) == NIBP_SCHED_RUN_SLOT,
	      "las 23:00 es slot (nocturno)");
	/* El slot nuevo ya cancelo el reintento. */
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 23, 1, 30)) == NIBP_SCHED_NONE,
	      "reintento cancelado por el slot nuevo");

	/* Reintento pendiente que cruza a la noche sin slot en medio (retry_delay largo). */
	nibp_sched_policy_t slow = POL;

	slow.retry_delay_s = 600;
	nibp_sched_begin(&st, &CFG, &slow, at(2026, 10, 17, 22, 40, 0), true);
	(void)nibp_sched_poll(&st, &CFG, &slow, at(2026, 10, 17, 22, 41, 0));   /* arranque */
	CHECK(nibp_sched_request_retry(&st, &CFG, &slow, at(2026, 10, 17, 22, 55, 0)), "22:55 de dia");
	CHECK(nibp_sched_poll(&st, &CFG, &slow, at(2026, 10, 17, 23, 0, 0)) == NIBP_SCHED_RUN_SLOT, "slot 23:00");
}

/* Medición de arranque omitida o inválida de NOCHE: se reintenta igual (nibp_sched_request_retry_any). */
static void test_start_retry_at_night(void)
{
	printf("reintento de la medicion de arranque, tambien de noche\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 1, 10, 0);   /* inicio a la 01:10 */

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, t0) == t0 + 60U, "arranque al minuto de iniciar");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, t0 + 59U) == NIBP_SCHED_NONE, "a los 59 s nada");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, t0 + 60U) == NIBP_SCHED_RUN_START, "a los 60 s la medicion de arranque");
	CHECK(!nibp_sched_request_retry(&st, &CFG, &POL, t0 + 61U), "el reintento normal no vale de noche");
	CHECK(nibp_sched_request_retry_any(&st, &POL, t0 + 61U), "el de arranque si");
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, t0 + 61U) == t0 + 181U, "proximo evento = reintento");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, t0 + 181U) == NIBP_SCHED_RUN_RETRY, "reintenta a las 01:13 (noche)");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, t0 + 182U) == NIBP_SCHED_NONE, "una sola vez");
	/* Un reintento normal posterior vuelve a ser solo de día. */
	(void)nibp_sched_request_retry_any(&st, &POL, t0 + 200U);
	st.retry_armed = false;
	CHECK(!nibp_sched_request_retry(&st, &CFG, &POL, t0 + 300U) && !st.retry_armed, "normal sigue siendo solo de dia");
}

static void test_retry_cancelled_by_slot(void)
{
	printf("un slot nuevo cancela el reintento pendiente\n");
	nibp_sched_state_t st;
	nibp_sched_policy_t slow = POL;

	slow.retry_delay_s = 3600;
	nibp_sched_begin(&st, &CFG, &slow, at(2026, 10, 17, 7, 10, 0), true);
	(void)nibp_sched_poll(&st, &CFG, &slow, at(2026, 10, 17, 7, 11, 0));   /* arranque */
	CHECK(nibp_sched_request_retry(&st, &CFG, &slow, at(2026, 10, 17, 7, 20, 0)), "armado");
	CHECK(nibp_sched_poll(&st, &CFG, &slow, at(2026, 10, 17, 7, 30, 0)) == NIBP_SCHED_RUN_SLOT, "slot 07:30");
	/* El reintento habria vencido a las 08:20, pero el slot de las 07:30 lo cancelo; ademas el slot de las
	 * 08:00 esta 20 min atrasado y se omite: no sale nada. */
	CHECK(nibp_sched_poll(&st, &CFG, &slow, at(2026, 10, 17, 8, 20, 0)) == NIBP_SCHED_NONE,
	      "reintento cancelado y slot atrasado omitido");
	CHECK(nibp_sched_poll(&st, &CFG, &slow, at(2026, 10, 17, 8, 30, 0)) == NIBP_SCHED_RUN_SLOT, "08:30 normal");
}

static void test_clock_jumps(void)
{
	printf("saltos del reloj\n");
	nibp_sched_state_t st;
	const uint32_t t0 = at(2026, 10, 17, 9, 0, 0);

	nibp_sched_begin(&st, &CFG, &POL, t0, true);
	(void)run_span(&st, t0, at(2026, 10, 17, 10, 0, 0), 1, NULL);   /* arranque + 09:30 + 10:00 */

	/* Retrocede 2 h: ya habia atendido 10:00, no hay que ejecutar nada ni en rafaga. */
	uint32_t n = 0;

	for (uint32_t t = at(2026, 10, 17, 8, 10, 0); t < at(2026, 10, 17, 8, 29, 0); t++) {
		if (nibp_sched_poll(&st, &CFG, &POL, t) != NIBP_SCHED_NONE) n++;
	}
	CHECK(n == 0, "tras retroceder no se ejecuta nada (%u)", (unsigned)n);
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 17, 8, 30, 0)) == NIBP_SCHED_RUN_SLOT,
	      "el slot de las 08:30 se ejecuta al volver a vencer");

	/* Retrocede por debajo del inicio de la sesion: se vuelve a basar sin ejecutar nada. */
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 15, 12, 0, 0)) == NIBP_SCHED_NONE,
	      "salto a dias atras");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, at(2026, 10, 15, 12, 30, 0)) == NIBP_SCHED_RUN_SLOT,
	      "y sigue el calendario");
}

static void test_unsynced(void)
{
	printf("sin hora programada: periodo fijo desde el inicio\n");
	nibp_sched_state_t st;
	const uint32_t t0 = 5000;   /* segundos de uptime */

	nibp_sched_begin(&st, &CFG, &POL, t0, false);
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, t0) == t0 + 60U, "arranque a +60 s");
	const counts_t c = run_span(&st, t0, t0 + 3U * 1800U + 10U, 1, NULL);

	CHECK(c.n_start == 1 && c.first_start == t0 + 60U, "arranque");
	CHECK(c.n_slot == 3, "slots a +30, +60 y +90 min, hubo %u", (unsigned)c.n_slot);
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, t0 + 3U * 1800U + 10U) == t0 + 4U * 1800U,
	      "proximo slot a +120 min");
	/* Sin hora el reintento no distingue dia/noche. */
	CHECK(nibp_sched_request_retry(&st, &CFG, &POL, t0 + 100U), "reintento sin hora");
}

static void test_rebase(void)
{
	printf("cambio de base de tiempo en plena sesion\n");
	nibp_sched_state_t st;
	const uint32_t up0 = 40;   /* uptime al iniciar */

	nibp_sched_begin(&st, &CFG, &POL, up0, false);
	/* A los 20 s la hora queda programada: 06:59:50 con 20 s de sesion. */
	const uint32_t now = at(2026, 10, 17, 6, 59, 50);

	nibp_sched_rebase(&st, &CFG, &POL, now, true, 20U);
	CHECK(st.synced && !st.start_done, "synced, arranque pendiente");
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, now) == now - 20U + 60U, "arranque sigue a +60 s de sesion");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, now + 39U) == NIBP_SCHED_NONE, "07:00:29 nada");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, now + 40U) == NIBP_SCHED_RUN_START, "arranque a +60 s");
	/* Un rebase posterior NO repite el arranque. */
	nibp_sched_rebase(&st, &CFG, &POL, 9000, false, 200U);
	CHECK(st.start_done, "start_done se conserva");
	CHECK(nibp_sched_poll(&st, &CFG, &POL, 9001) == NIBP_SCHED_NONE, "no repite el arranque");
	nibp_sched_end(&st);
	CHECK(nibp_sched_poll(&st, &CFG, &POL, 99999) == NIBP_SCHED_NONE, "sin sesion nada");
	CHECK(!nibp_sched_request_retry(&st, &CFG, &POL, 99999), "sin sesion no hay reintento");
	CHECK(nibp_sched_next_event(&st, &CFG, &POL, 99999) == 0U, "sin sesion next_event = 0");
}

/* Build de prueba (CONFIG_HOLTER_TEST, PROTOCOLO_VALIDACION.md §6): periodo fijo de 330 s desde el inicio, aunque la
 * hora esté programada (nibp_control.c fuerza synced = false), y sin reintentos. Sesión de 15 min = 900 s: mediciones
 * a los 60 s (arranque, reposo), 330 s (5:30, ejercicio) y 660 s (11:00, golpes); ninguna más hasta 990 s. El
 * periodo de 5,5 min NO divide a la hora: en este modo no hace falta. Se recorre segundo a segundo. */
static void test_test_build_schedule(void)
{
	printf("- build de prueba: periodo fijo de 330 s\n");
	const nibp_sched_policy_t pol = { .start_delay_s = 60, .retry_delay_s = 120, .late_max_s = 120,
					  .unsynced_period_s = 330 };
	nibp_sched_state_t st;
	const uint32_t t0 = 5000;   /* reloj monótono (s), cualquier origen */
	uint32_t runs[8], kinds[8];
	unsigned n = 0;

	CHECK(nibp_sched_policy_valid(&pol), "politica de prueba valida");
	nibp_sched_begin(&st, &CFG, &pol, t0, false);
	for (uint32_t now = t0; now <= t0 + 989U; now++) {
		const nibp_sched_run_t r = nibp_sched_poll(&st, &CFG, &pol, now);

		if (r != NIBP_SCHED_NONE && n < 8) {
			runs[n] = now - t0;
			kinds[n] = (uint32_t)r;
			n++;
		}
	}
	CHECK(n == 3, "3 mediciones antes de 990 s, hubo %u", n);
	CHECK(n >= 1 && runs[0] == 60 && kinds[0] == NIBP_SCHED_RUN_START, "P1 = arranque a los 60 s (%u)", n ? runs[0] : 0);
	CHECK(n >= 2 && runs[1] == 330 && kinds[1] == NIBP_SCHED_RUN_SLOT, "P2 = slot a los 330 s (%u)", n > 1 ? runs[1] : 0);
	CHECK(n >= 3 && runs[2] == 660 && kinds[2] == NIBP_SCHED_RUN_SLOT, "P3 = slot a los 660 s (%u)", n > 2 ? runs[2] : 0);
	CHECK(nibp_sched_poll(&st, &CFG, &pol, t0 + 990U) == NIBP_SCHED_RUN_SLOT, "el 4o caeria a los 990 s (16:30)");
	CHECK(st.n_skipped == 0, "ningun slot omitido (%u)", (unsigned)st.n_skipped);

	/* Con el sondeo real del hilo (cada ~1 s, con atraso de hasta 1 s) las mediciones caen a <= 1 s de lo previsto. */
	nibp_sched_begin(&st, &CFG, &pol, t0, false);
	n = 0;
	for (uint32_t now = t0; now <= t0 + 900U; now += ((now % 3U) == 0U) ? 2U : 1U) {
		if (nibp_sched_poll(&st, &CFG, &pol, now) != NIBP_SCHED_NONE && n < 8) {
			runs[n++] = now - t0;
		}
	}
	CHECK(n == 3 && runs[0] - 60U <= 1U && runs[1] - 330U <= 1U && runs[2] - 660U <= 1U,
	      "con sondeo irregular: %u mediciones (%u, %u, %u)", n, n ? runs[0] : 0, n > 1 ? runs[1] : 0, n > 2 ? runs[2] : 0);

	/* Ciclo OMITIDO (falla pasajera) en el build de prueba: nibp_control.c pide un reintento con
	 * nibp_sched_request_retry_any() y el policy de prueba trae retry_delay_s = 30 (HOLTER_TEST_NIBP_RETRY_DELAY_S).
	 * Se omiten las tres mediciones: cada una se repite 30 s después (90, 360, 690) y los slots no se corren. */
	const nibp_sched_policy_t pol_r = { .start_delay_s = 60, .retry_delay_s = 30, .late_max_s = 120,
					    .unsynced_period_s = 330 };

	nibp_sched_begin(&st, &CFG, &pol_r, t0, false);
	n = 0;
	for (uint32_t now = t0; now <= t0 + 989U; now++) {
		const nibp_sched_run_t r = nibp_sched_poll(&st, &CFG, &pol_r, now);

		if (r != NIBP_SCHED_NONE && n < 8) {
			runs[n] = now - t0;
			kinds[n] = (uint32_t)r;
			n++;
			if (r != NIBP_SCHED_RUN_RETRY) {
				CHECK(nibp_sched_request_retry_any(&st, &pol_r, now), "reintento pedido a los %u s", now - t0);
			}
		}
	}
	CHECK(n == 6 && runs[0] == 60 && runs[1] == 90 && kinds[1] == NIBP_SCHED_RUN_RETRY && runs[2] == 330 &&
	      runs[3] == 360 && kinds[3] == NIBP_SCHED_RUN_RETRY && runs[4] == 660 && runs[5] == 690 &&
	      kinds[5] == NIBP_SCHED_RUN_RETRY,
	      "omitidos y reintentados: %u eventos (%u %u %u %u %u %u)", n, runs[0], runs[1], runs[2], runs[3], runs[4],
	      runs[5]);
}

int main(void)
{
	test_cfg();
	test_enumerate_day();
	test_boundaries();
	test_every_second();
	test_policy();
	test_start_and_first_slot();
	test_start_at_exact_slot();
	test_full_day_count();
	test_poll_granularity();
	test_late_slots();
	test_retry();
	test_start_retry_at_night();
	test_retry_cancelled_by_slot();
	test_clock_jumps();
	test_unsynced();
	test_rebase();
	test_test_build_schedule();
	if (g_fail == 0) {
		printf("test_nibp_sched: TODO OK\n");
		return 0;
	}
	printf("test_nibp_sched: %d FALLAS\n", g_fail);
	return 1;
}
