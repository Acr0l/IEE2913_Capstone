#ifndef NIBP_SCHED_H_
#define NIBP_SCHED_H_

#include <stdbool.h>
#include <stdint.h>

/* ============================================================================
 *  nibp_sched.h — Planificador NIBP por slots ABSOLUTOS (Plan de cambios §4.2, paso 10).
 *
 *  Sin Zephyr ni app_config.h: se prueba en el PC (test_nibp_sched.c). Trabaja sobre el "epoch
 *  ingenuo" del RTC (la hora local como si fuera UTC, ver rtc_datetime.h), así que la hora del día
 *  sale del módulo 86400. Dos partes:
 *
 *  1) Calendario (sin estado). PRS-6, 40 mediciones/día:
 *       Día   [07:00, 23:00) cada 30 min -> 07:00, 07:30 ... 22:30   (32 slots)
 *       Noche [23:00, 07:00) cada 60 min -> 23:00, 00:00 ... 06:00   ( 8 slots)
 *     El siguiente slot se calcula desde la HORA, no con una cuenta relativa: el cambio de las 23:00
 *     y las derivas del reloj dejan de importar. Requisito: cada periodo divide a una hora
 *     (60 % min == 0) y las horas de cambio de régimen caen en una frontera de ambos periodos.
 *
 *  2) Planificador (nibp_sched_state_t + nibp_sched_poll). El hilo NIBP lo consulta cada ~1 s con la
 *     hora actual y recibe QUÉ ejecutar:
 *       - RUN_START: medición de arranque, `start_delay_s` (60 s) después del inicio de la sesión. No
 *         ocupa un slot: prueba funcional de bomba, válvula y sensor.
 *       - RUN_SLOT: llegó un slot. Un slot que vence dentro de los primeros `start_delay_s` o que se
 *         detecta con más de `late_max_s` de atraso (hilo ocupado, salto del reloj) se OMITE: los
 *         slots perdidos se saltan, nunca se acumulan ni se ejecutan en ráfaga.
 *       - RUN_RETRY: reintento único (S4) pedido con nibp_sched_request_retry(), solo de día.
 *     Sin hora programada (synced = false) el calendario no existe: se usa un periodo fijo
 *     (`unsynced_period_s`) contado desde el inicio de la sesión, sobre un reloj monótono.
 *     El poll es autorreparable ante saltos del reloj: si la hora retrocede no ejecuta nada hasta
 *     que vuelva a vencer un slot posterior al último atendido.
 * ============================================================================ */

typedef struct {
	uint8_t  day_start_hour;    /* 7  */
	uint8_t  day_end_hour;      /* 23 (exclusivo) */
	uint16_t day_period_min;    /* 30 */
	uint16_t night_period_min;  /* 60 */
} nibp_sched_cfg_t;

/* true si la configuración cumple los requisitos de arriba. */
bool nibp_sched_cfg_valid(const nibp_sched_cfg_t *c);

/* true si `epoch` cae en el régimen diurno. */
bool nibp_sched_is_day(const nibp_sched_cfg_t *c, uint32_t epoch);

/* Slot más reciente <= epoch (un epoch que ya es un slot se devuelve a sí mismo). */
uint32_t nibp_sched_prev_slot(const nibp_sched_cfg_t *c, uint32_t epoch);

/* Primer slot ESTRICTAMENTE posterior a epoch. */
uint32_t nibp_sched_next_slot(const nibp_sched_cfg_t *c, uint32_t epoch);

/* Cantidad de slots de un día completo (40 con la configuración del plan). */
uint32_t nibp_sched_slots_per_day(const nibp_sched_cfg_t *c);

/* ---------------------------------------------------------------------------------------------
 *  Planificador
 * --------------------------------------------------------------------------------------------- */
typedef struct {
	uint32_t start_delay_s;      /* 60: medición de arranque y guarda "≥ 60 s desde el inicio" */
	uint32_t retry_delay_s;      /* 120: reintento tras una medición inválida (S4) */
	uint32_t late_max_s;         /* 120: atraso máximo con el que un slot todavía se ejecuta */
	uint32_t unsynced_period_s;  /* 1800: periodo fijo sin hora programada */
} nibp_sched_policy_t;

/* true si la política es usable (periodo sin hora > 0, tolerancia de atraso > 0). */
bool nibp_sched_policy_valid(const nibp_sched_policy_t *p);

typedef enum {
	NIBP_SCHED_NONE = 0,    /* nada vence */
	NIBP_SCHED_RUN_START,   /* medición de arranque */
	NIBP_SCHED_RUN_SLOT,    /* slot del calendario (o del periodo fijo sin hora) */
	NIBP_SCHED_RUN_RETRY,   /* reintento único tras una medición inválida */
} nibp_sched_run_t;

typedef struct {
	bool     active;        /* hay una sesión planificada */
	bool     synced;        /* true: la hora es el epoch del RTC; false: reloj monótono */
	bool     start_done;    /* la medición de arranque ya se entregó */
	bool     retry_armed;
	bool     retry_any;     /* el reintento armado vale también de noche (el de la medición de arranque) */
	uint32_t t0;            /* inicio de la sesión en la base de tiempo de `now` */
	uint32_t last_slot;     /* último slot atendido u omitido */
	uint32_t retry_at;
	uint32_t n_skipped;     /* slots omitidos por tiempo (ventana de arranque, atraso) */
} nibp_sched_state_t;

/* Nueva sesión: limpia todo (incluidos contadores) y programa la medición de arranque. */
void nibp_sched_begin(nibp_sched_state_t *st, const nibp_sched_cfg_t *c, const nibp_sched_policy_t *p,
		      uint32_t now, bool synced);

/* Cambio de base de tiempo en plena sesión (la hora quedó programada, o dejó de estarlo) sin repetir
 * la medición de arranque: `elapsed_s` es el tiempo transcurrido desde el inicio de la sesión. Los
 * slots ya vencidos en la base nueva se dan por atendidos y se cancela cualquier reintento. */
void nibp_sched_rebase(nibp_sched_state_t *st, const nibp_sched_cfg_t *c, const nibp_sched_policy_t *p,
		       uint32_t now, bool synced, uint32_t elapsed_s);

/* Fin de la sesión: poll devuelve NIBP_SCHED_NONE hasta el próximo begin. */
void nibp_sched_end(nibp_sched_state_t *st);

/* Qué hay que ejecutar ahora. Cada evento se entrega UNA sola vez. Prioridad: arranque, slot,
 * reintento. Se llama con la hora actual; no hace falta llamarlo en cada segundo exacto. */
nibp_sched_run_t nibp_sched_poll(nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
				 const nibp_sched_policy_t *p, uint32_t now);

/* Arma el reintento único `retry_delay_s` después de `now`. false (y no arma nada) si no hay sesión
 * o con hora programada y `now` es de noche (S4: solo de día). No se reintenta un reintento: eso lo
 * decide el llamador. Un slot nuevo cancela el reintento pendiente. */
bool nibp_sched_request_retry(nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
			      const nibp_sched_policy_t *p, uint32_t now);

/* Como nibp_sched_request_retry() pero también de noche: para la medición de ARRANQUE (prueba funcional al
 * iniciar el monitoreo), que si no se hace o sale inválida dejaría al cuidador sin presión hasta el próximo
 * slot (hasta 60 min de noche). false solo si no hay sesión. */
bool nibp_sched_request_retry_any(nibp_sched_state_t *st, const nibp_sched_policy_t *p, uint32_t now);

/* Hora del próximo evento (arranque, slot o reintento), en la base de tiempo de `now`. Sirve para
 * registrar "próxima medición en N s"; 0 si no hay sesión. */
uint32_t nibp_sched_next_event(const nibp_sched_state_t *st, const nibp_sched_cfg_t *c,
			       const nibp_sched_policy_t *p, uint32_t now);

#endif /* NIBP_SCHED_H_ */
