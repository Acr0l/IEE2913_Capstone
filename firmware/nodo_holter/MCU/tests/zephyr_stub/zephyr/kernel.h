#ifndef STUB_ZEPHYR_KERNEL_H_
#define STUB_ZEPHYR_KERNEL_H_
/* Entorno de PRUEBA en el PC: reemplaza solo lo que storage_sd.c usa de Zephyr, con la semántica mínima para
 * ejecutar su lógica (colas, hora simulada, archivos en una carpeta del PC). No es Zephyr. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <math.h>

typedef long atomic_t;
typedef long atomic_val_t;
static inline long atomic_get(const atomic_t *a) { return *a; }
static inline void atomic_set(atomic_t *a, long v) { *a = v; }
static inline long atomic_inc(atomic_t *a) { return (*a)++; }
static inline bool atomic_cas(atomic_t *a, long o, long n) { if (*a == o) { *a = n; return true; } return false; }

#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#define CLAMP(v, lo, hi) (((v) < (lo)) ? (lo) : (((v) > (hi)) ? (hi) : (v)))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ARG_UNUSED(x) (void)(x)
#define IS_ENABLED(x) ((x) + 0)
#define BUILD_ASSERT(cond, msg) _Static_assert(cond, msg)

typedef struct { int64_t ms; } k_timeout_t;
#define K_NO_WAIT ((k_timeout_t){ 0 })
#define K_FOREVER ((k_timeout_t){ -1 })
#define K_MSEC(x) ((k_timeout_t){ (x) })

/* Reloj simulado: la prueba lo avanza a mano. */
extern int64_t stub_now_ms;
static inline int64_t k_uptime_get(void) { return stub_now_ms; }
static inline int32_t k_msleep(int32_t ms) { stub_now_ms += ms; return 0; }
/* Contador de ciclos del reloj del sistema (en el nRF52840, el RTC a 32 768 Hz), derivado del reloj simulado. */
#define STUB_CYC_PER_SEC 32768
static inline uint32_t k_cycle_get_32(void) { return (uint32_t)((stub_now_ms * STUB_CYC_PER_SEC) / 1000); }

struct k_mutex { int dummy; };
#define K_MUTEX_DEFINE(n) struct k_mutex n
static inline int k_mutex_lock(struct k_mutex *m, k_timeout_t t) { (void)m; (void)t; return 0; }
static inline int k_mutex_unlock(struct k_mutex *m) { (void)m; return 0; }

struct k_sem { unsigned count, limit; };
#define K_SEM_DEFINE(n, i, l) struct k_sem n = { (i), (l) }
static inline int k_sem_take(struct k_sem *s, k_timeout_t t) { (void)t; if (s->count) { s->count--; return 0; } return -EBUSY; }
static inline void k_sem_give(struct k_sem *s) { if (s->count < s->limit) { s->count++; } }
static inline void k_sem_reset(struct k_sem *s) { s->count = 0; }

struct k_spinlock { int dummy; };
typedef int k_spinlock_key_t;

struct k_msgq {
	size_t msg_size;
	unsigned max_msgs, used, rd, wr;
	uint8_t *buf;
};
#define K_MSGQ_DEFINE(name, size, n, align)                                              \
	static uint8_t name##_buf[(size) * (n)];                                         \
	static struct k_msgq name = { (size), (n), 0, 0, 0, name##_buf }
static inline int k_msgq_put(struct k_msgq *q, const void *d, k_timeout_t t)
{
	(void)t;
	if (q->used >= q->max_msgs) { return -ENOMSG; }
	memcpy(q->buf + (size_t)q->wr * q->msg_size, d, q->msg_size);
	q->wr = (q->wr + 1) % q->max_msgs;
	q->used++;
	return 0;
}
static inline int k_msgq_get(struct k_msgq *q, void *d, k_timeout_t t)
{
	(void)t;
	if (q->used == 0) { return -ENOMSG; }
	memcpy(d, q->buf + (size_t)q->rd * q->msg_size, q->msg_size);
	q->rd = (q->rd + 1) % q->max_msgs;
	q->used--;
	return 0;
}
static inline unsigned k_msgq_num_used_get(struct k_msgq *q) { return q->used; }
static inline unsigned k_msgq_num_free_get(struct k_msgq *q) { return q->max_msgs - q->used; }
static inline void k_msgq_purge(struct k_msgq *q) { q->used = q->rd = q->wr = 0; }

/* k_poll y los hilos: la prueba ejecuta el cuerpo del lazo a mano. */
struct k_poll_event { int type, mode; void *obj; uint32_t state; };
#define K_POLL_TYPE_MSGQ_DATA_AVAILABLE 1
#define K_POLL_MODE_NOTIFY_ONLY 0
#define K_POLL_STATE_NOT_READY 0
#define K_POLL_EVENT_STATIC_INITIALIZER(t, m, o, tag) { (t), (m), (o), 0 }
static inline int k_poll(struct k_poll_event *e, int n, k_timeout_t t) { (void)e; (void)n; (void)t; return 0; }

struct k_thread { int dummy; };
typedef void *k_tid_t;
#define K_THREAD_STACK_DEFINE(n, s) static char n[s]
static inline k_tid_t k_thread_create(struct k_thread *t, char *st, size_t sz, void (*e)(void *, void *, void *),
				      void *a, void *b, void *c, int prio, uint32_t opt, k_timeout_t d)
{ (void)t; (void)st; (void)sz; (void)e; (void)a; (void)b; (void)c; (void)prio; (void)opt; (void)d; return NULL; }
static inline int k_thread_name_set(struct k_thread *t, const char *n) { (void)t; (void)n; return 0; }

static inline k_spinlock_key_t k_spin_lock(struct k_spinlock *l) { (void)l; return 0; }
static inline void k_spin_unlock(struct k_spinlock *l, k_spinlock_key_t k) { (void)l; (void)k; }

/* Trabajos retrasados (los implementa la prueba que los usa: test_aux_io.c). */
struct k_work { int unused; };
struct k_work_delayable { struct k_work work; };
typedef void (*k_work_handler_t)(struct k_work *);
void k_work_init_delayable(struct k_work_delayable *w, k_work_handler_t h);
int k_work_reschedule(struct k_work_delayable *w, k_timeout_t d);
int k_work_cancel_delayable(struct k_work_delayable *w);
#ifndef BIT
#define BIT(n) (1UL << (n))
#endif
#endif
