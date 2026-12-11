#include "nibp_sched.h"

#include <stddef.h>

#define SEC_PER_DAY   86400U
#define SEC_PER_HOUR  3600U

bool nibp_sched_cfg_valid(const nibp_sched_cfg_t *c)
{
	if (c == NULL || c->day_start_hour >= c->day_end_hour || c->day_end_hour > 24U) {
		return false;
	}
	if (c->day_period_min == 0U || c->night_period_min == 0U) {
		return false;
	}
	/* Cada periodo divide a una hora: las fronteras horarias (07:00 y 23:00) son slots de ambos. */
	return (60U % c->day_period_min) == 0U && (60U % c->night_period_min) == 0U;
}

bool nibp_sched_is_day(const nibp_sched_cfg_t *c, uint32_t epoch)
{
	const uint32_t hour = (epoch % SEC_PER_DAY) / SEC_PER_HOUR;

	return hour >= c->day_start_hour && hour < c->day_end_hour;
}

static uint32_t period_s(const nibp_sched_cfg_t *c, uint32_t epoch)
{
	return (nibp_sched_is_day(c, epoch) ? c->day_period_min : c->night_period_min) * 60U;
}

uint32_t nibp_sched_prev_slot(const nibp_sched_cfg_t *c, uint32_t epoch)
{
	const uint32_t p = period_s(c, epoch);

	/* El epoch ingenuo arranca en una medianoche, así que los múltiplos del periodo coinciden con
	 * los slots. Como el cambio de régimen cae en una frontera de ambos periodos, el múltiplo
	 * anterior sigue siendo del mismo régimen que `epoch`. */
	return (epoch / p) * p;
}

uint32_t nibp_sched_next_slot(const nibp_sched_cfg_t *c, uint32_t epoch)
{
	const uint32_t p = period_s(c, epoch);

	return (epoch / p + 1U) * p;
}

uint32_t nibp_sched_slots_per_day(const nibp_sched_cfg_t *c)
{
	const uint32_t day_s = (uint32_t)(c->day_end_hour - c->day_start_hour) * SEC_PER_HOUR;
	const uint32_t night_s = SEC_PER_DAY - day_s;

	return day_s / (c->day_period_min * 60U) + night_s / (c->night_period_min * 60U);
}

/* ============================================================================
 *  Planificador (paso 10)
 * ============================================================================ */

bool nibp_sched_policy_valid(const nibp_sched_policy_t *p)
{
	return p != NULL && p->unsynced_period_s > 0U && p->late_max_s > 0U;
}

/* Slot más reciente <= now en la base de tiempo de la sesión. Exige now >= st->t0 (sin hora: los slots
 * son t0 + k * periodo). */
static uint32_t slot_prev(const nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
			  const nibp_sched_policy_t *p, uint32_t now)
{
	if (st->synced) {
		return nibp_sched_prev_slot(c, now);
	}
	return st->t0 + ((now - st->t0) / p->unsynced_period_s) * p->unsynced_period_s;
}

/* Primer slot estrictamente posterior a now. */
static uint32_t slot_next(const nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
			  const nibp_sched_policy_t *p, uint32_t now)
{
	if (st->synced) {
		return nibp_sched_next_slot(c, now);
	}
	return slot_prev(st, c, p, now) + p->unsynced_period_s;
}

void nibp_sched_rebase(nibp_sched_state_t *st, const nibp_sched_cfg_t *c, const nibp_sched_policy_t *p,
		       uint32_t now, bool synced, uint32_t elapsed_s)
{
	st->synced = synced;
	st->t0 = (elapsed_s <= now) ? (now - elapsed_s) : 0U;
	st->last_slot = slot_prev(st, c, p, now);   /* los slots ya vencidos se dan por atendidos */
	st->retry_armed = false;
}

void nibp_sched_begin(nibp_sched_state_t *st, const nibp_sched_cfg_t *c, const nibp_sched_policy_t *p,
		      uint32_t now, bool synced)
{
	*st = (nibp_sched_state_t){ .active = true };
	nibp_sched_rebase(st, c, p, now, synced, 0U);
}

void nibp_sched_end(nibp_sched_state_t *st)
{
	st->active = false;
	st->retry_armed = false;
}

nibp_sched_run_t nibp_sched_poll(nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
				 const nibp_sched_policy_t *p, uint32_t now)
{
	if (!st->active) {
		return NIBP_SCHED_NONE;
	}

	/* El reloj retrocedió más de lo que lleva la sesión (reprogramación): se vuelve a basar. */
	if (now < st->t0) {
		st->t0 = now;
		st->last_slot = slot_prev(st, c, p, now);
		st->retry_armed = false;
	}

	const uint32_t start_at = st->t0 + p->start_delay_s;
	const uint32_t ps = slot_prev(st, c, p, now);

	/* Salto hacia atrás: no se ejecuta nada hasta que venza un slot posterior al último atendido. */
	if (ps < st->last_slot) {
		st->last_slot = ps;
	}

	/* 1. Medición de arranque. Si además había un slot vencido, la medición de arranque lo cubre. */
	if (!st->start_done && now >= start_at) {
		st->start_done = true;
		st->retry_armed = false;
		if (ps > st->last_slot) {
			st->last_slot = ps;
			st->n_skipped++;
		}
		return NIBP_SCHED_RUN_START;
	}

	/* 2. Slot. Un slot nuevo cancela el reintento pendiente. Dentro de la ventana de arranque o con
	 * demasiado atraso se omite: no se acumula ni se recupera. */
	if (ps > st->last_slot) {
		st->last_slot = ps;
		st->retry_armed = false;
		if (now < start_at || (now - ps) > p->late_max_s) {
			st->n_skipped++;
		} else {
			return NIBP_SCHED_RUN_SLOT;
		}
	}

	/* 3. Reintento único, solo de día cuando hay hora. */
	if (st->retry_armed && now >= st->retry_at) {
		st->retry_armed = false;
		if (!st->synced || st->retry_any || nibp_sched_is_day(c, now)) {
			return NIBP_SCHED_RUN_RETRY;
		}
	}
	return NIBP_SCHED_NONE;
}

bool nibp_sched_request_retry(nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
			      const nibp_sched_policy_t *p, uint32_t now)
{
	if (!st->active || (st->synced && !nibp_sched_is_day(c, now))) {
		return false;
	}
	st->retry_armed = true;
	st->retry_any = false;
	st->retry_at = now + p->retry_delay_s;
	return true;
}

bool nibp_sched_request_retry_any(nibp_sched_state_t *st, const nibp_sched_policy_t *p, uint32_t now)
{
	if (!st->active) {
		return false;
	}
	st->retry_armed = true;
	st->retry_any = true;
	st->retry_at = now + p->retry_delay_s;
	return true;
}

uint32_t nibp_sched_next_event(const nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
			       const nibp_sched_policy_t *p, uint32_t now)
{
	if (!st->active) {
		return 0U;
	}
	if (now < st->t0) {
		now = st->t0;
	}

	/* Antes de la medición de arranque ese es el único evento real: un slot que caiga en la ventana
	 * se omite y uno posterior llega después. */
	if (!st->start_done) {
		return st->t0 + p->start_delay_s;
	}

	uint32_t ev = slot_next(st, c, p, now);

	if (st->retry_armed && st->retry_at < ev) {
		ev = st->retry_at;
	}
	return ev;
}
