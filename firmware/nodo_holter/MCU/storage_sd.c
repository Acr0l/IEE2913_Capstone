/* ============================================================================
 *  storage_sd.c — ALMACENAMIENTO EN microSD. Plan MCU §5. Formato en sd_format.h; API y
 *  máquina de estados en storage_sd.h.
 *
 *  Un único dueño del archivo: el hilo SD (storage_sd_thread). Los demás módulos le envían datos,
 *  eventos y comandos por tres colas (datos, eventos, comandos) con funciones tipadas, y el hilo las
 *  espera juntas con k_poll. No existe mutex de archivo: nadie más toca FatFs.
 *
 *  La lógica se compila SOLO con CONFIG_HOLTER_ENABLE_SD=y (Kconfig, por defecto y). Con "n" este
 *  archivo solo aporta stubs: sin hilo, sin SPI, sin sistema de archivos y sin checkpoint de watchdog.
 * ============================================================================ */

#include "storage_sd.h"
#include "telemetry.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(storage_sd, LOG_LEVEL_INF);

#if defined(CONFIG_HOLTER_ENABLE_SD)

#include "alarm_manager.h"
#include "battery_monitor.h"
#include "ble_gatt.h"
#include "nibp_control.h"
#include "nibp_health.h"
#include "saadc_stream.h"
#include "watchdog.h"
#include "rtc_datetime.h"
#include "rtc_time.h"
#include "nvs_thresholds.h"
#include "test_instr.h"

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/fs/fs.h>
#include <zephyr/pm/device.h>
#include <zephyr/storage/disk_access.h>
#include <ff.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

_Static_assert(NIBP_FAULT_COUNT == SDF_FAULT_SLOTS, "la trama de cierre cuenta una falla por cada nibp_fault_t");

#define DISK_NAME       "SD"
#define MOUNT_POINT     "/SD:"

/* El bus SPI y el CS de la tarjeta. El CS es un GPIO que el controlador SPI configura como salida: con
 * VCC apagado hay que dejarlo DESCONECTADO (si no, alimenta la tarjeta por los diodos ESD). */
#define SD_SPI_NODE DT_NODELABEL(spi1)
static const struct device *const spi_dev = DEVICE_DT_GET(SD_SPI_NODE);
static const struct gpio_dt_spec sd_cs = GPIO_DT_SPEC_GET_BY_IDX(SD_SPI_NODE, cs_gpios, 0);

static FATFS fat_fs;
static struct fs_mount_t mount = {
	.type = FS_FATFS,
	.mnt_point = MOUNT_POINT,
	.fs_data = &fat_fs,
	.flags = FS_MOUNT_FLAG_NO_FORMAT,   /* una tarjeta sin formato es un error, no se formatea */
};

/* ---- Estado del archivo: SOLO lo toca el hilo SD ---- */
static struct fs_file_t data_file;
static bool     file_open;
static bool     fs_mounted;
static uint32_t file_pos;            /* bytes confirmados en el archivo (múltiplo de 512) */
static bool     disk_full;           /* el último fs_write indicó tarjeta llena */

#define STORAGE_STACK_SIZE 3584
K_THREAD_STACK_DEFINE(storage_stack, STORAGE_STACK_SIZE);
static struct k_thread storage_tid;

/* ------------------------------------------------------------------------
 *  Colas (productores -> hilo SD)
 * ------------------------------------------------------------------------ */
/* DATA_PRS_END no lleva datos: marca el fin de un ciclo de presión y viaja por la cola de datos para llegar
 * DESPUÉS de todos los grupos del ciclo. */
typedef enum { DATA_ECG = 1, DATA_PRS = 2, DATA_PRS_END = 3 } data_type_t;

typedef struct {                       /* ≈ 112 B */
	uint8_t  type;                 /* data_type_t */
	uint8_t  flags;                /* SD_FLAG_* */
	uint8_t  n;
	uint8_t  rsv;
	uint32_t t;
	uint32_t idx;
#ifdef CONFIG_HOLTER_TEST
	uint32_t t_enq;                /* k_cycle_get_32() al encolar: latencia de escritura (test_instr.c) */
#endif
	union {
		uint16_t ecg[STORAGE_ECG_BLOCK_MAX];
		struct {
			uint16_t dc[STORAGE_PRS_BLOCK_MAX];
			uint16_t ac[STORAGE_PRS_BLOCK_MAX];
		} prs;
	} u;
} data_item_t;

typedef struct {                       /* 16 B */
	uint32_t t;
	uint8_t  kind;                 /* SDF_EVT_* */
	uint8_t  code;
	uint8_t  critical;
	uint8_t  rsv;
	int16_t  v[3];
	uint16_t rsv2;
} event_item_t;

typedef enum { CMD_OPEN = 1, CMD_CLOSE, CMD_RETRY, CMD_SYNC, CMD_SYNC_CANCEL, CMD_ERASE } cmd_type_t;

typedef struct {
	uint8_t  type;
	uint8_t  time_ok;
	uint8_t  arg;                  /* OPEN: % de batería; CLOSE: SD_STOP_*; SYNC: etiqueta del pedido */
	uint8_t  prio;                 /* SYNC: 1 = por el índice prioritario (start = rango) */
	uint32_t t;                    /* OPEN: hora de inicio; SYNC: primera trama (o primer rango) */
	uint32_t n;                    /* SYNC: cantidad de tramas */
} cmd_item_t;

K_MSGQ_DEFINE(data_q, sizeof(data_item_t), STORAGE_QUEUE_ITEMS, 4);
K_MSGQ_DEFINE(evt_q, sizeof(event_item_t), STORAGE_EVENT_QUEUE_ITEMS, 4);
K_MSGQ_DEFINE(cmd_q, sizeof(cmd_item_t), STORAGE_CMD_QUEUE_ITEMS, 4);
/* Tramas leídas para el histórico, hacia el hilo de envío BLE (ble_gatt.c). */
K_MSGQ_DEFINE(sync_q, sizeof(storage_sync_frame_t), SD_SYNC_QUEUE_FRAMES, 4);

static K_SEM_DEFINE(close_done_sem, 0, 1);
static K_SEM_DEFINE(erase_done_sem, 0, 1);
static int      erase_rc;              /* resultado del último borrado (lo escribe el hilo antes de erase_done_sem) */
static uint32_t erase_files;
static uint32_t erase_free_mb;

static atomic_t accepting;             /* 1 desde OPEN hasta que el hilo vuelve a IDLE */
static atomic_t drop_ecg;              /* bloques de ECG que no entraron en la cola */
static atomic_t drop_prs;              /* grupos de presión (y marcas de fin de ciclo) que no entraron en la cola */
static atomic_t drop_evt;              /* eventos que no entraron en la cola */
static uint32_t in_error_ecg;          /* bloques de ECG descartados por el hilo en ERROR (solo el hilo) */
static uint32_t in_error_prs;          /* grupos de presión descartados por el hilo en ERROR (solo el hilo) */
static uint32_t dropped_ecg_base;
static uint32_t dropped_prs_base;
static uint32_t dropped_evt_base;

/* ------------------------------------------------------------------------
 *  Estado del hilo
 * ------------------------------------------------------------------------ */
typedef enum {
	SD_IDLE = 0,
	SD_OPENING,
	SD_RECORDING,
	SD_CLOSING,
	SD_ERROR,
} sd_state_t;

static sd_state_t sd_state;

/* Datos de la sesión y contadores del cierre */
static uint32_t sess_start_epoch;
static bool     sess_time_ok;
static uint8_t  sess_battery;
static uint32_t frames_written;        /* en el archivo actual */
static uint32_t write_errors;
static uint32_t max_latency_ms;
static uint32_t event_counter;         /* eventos aceptados en la sesión (continúa tras una reapertura) */
static int64_t  last_sync_ms;
static int64_t  last_retry_ms;
static bool     retry_now;
static bool     in_recovery;           /* reabriendo tras un error de escritura (no reentrar) */
static bool     low_space;             /* poco espacio libre al abrir: 0x17 se mantiene */
static uint32_t last_free_mb;
static uint8_t  file_seq;              /* archivo dentro de la sesión: 0 el primero, +1 por cada reapertura */

/* Apertura con reintentos (SD_OPEN_ATTEMPTS) y diagnóstico del último fallo. */
typedef enum {
	SD_FAIL_NONE = 0,
	SD_FAIL_DISK_INIT = 1,   /* disk_access_init: la tarjeta no responde a la inicialización SPI */
	SD_FAIL_MOUNT = 2,       /* fs_mount: sin FAT legible (sin formato, exFAT o lectura fallida) */
	SD_FAIL_NAME = 3,        /* ya existen SD_FILE_MAX_SEQ archivos de ese día */
	SD_FAIL_OPEN = 4,        /* fs_open del archivo nuevo */
	SD_FAIL_HEADER = 5,      /* escritura del encabezado */
} sd_fail_stage_t;
static uint8_t  open_attempt;          /* intentos hechos en la apertura en curso */
static int64_t  open_retry_at_ms;      /* próximo intento (estado OPENING) */
static uint8_t  fail_stage;            /* sd_fail_stage_t del último fallo de apertura */
static int      fail_rc;               /* código de retorno de ese fallo */

/* Lo que el resto del sistema puede consultar sin tocar el archivo (storage_sync_info, Slow_Telemetry). */
static atomic_t pub_session;           /* session_id del archivo en curso */
static atomic_t pub_file_seq;
static atomic_t pub_frames;            /* tramas completas escritas en el archivo en curso */
static atomic_t pub_avail;             /* 1 = archivo abierto y legible para el histórico */
static atomic_t pub_prio;              /* entradas del índice prioritario | bit 16 = desbordado */

/* Índice prioritario: número de trama de cada trama no-ECG del archivo en curso, en orden de escritura. Solo lo
 * escribe el hilo SD (raw_write) y solo lo lee el hilo SD (sync_service). */
static uint32_t prio_index[SD_PRIO_INDEX_MAX];
static uint16_t prio_n;
static bool     prio_overflow;

/* Pedido de histórico en curso (solo el hilo SD). */
static bool     sync_active;
static bool     sync_prio;             /* el pedido es por el índice prioritario (sync_next/end son rangos) */
static uint32_t sync_next;             /* próxima trama (o rango) a leer */
static uint32_t sync_end;              /* una más que la última pedida */
static uint8_t  sync_tag;
static storage_sync_frame_t sync_buf;  /* estático: 524 B, no va a la pila del hilo */
static uint32_t sync_read_errors;

/* Buffers de trama (512 B cada uno):
 *   frame_buf  trama de ECG en armado.
 *   out_buf    presión, eventos y cierre (se arma y se escribe de inmediato).
 *   hdr_buf    encabezado. Aparte para no pisar la trama pendiente cuando una reapertura por error de
 *              escritura reescribe esa trama en el archivo nuevo. */
static uint8_t  frame_buf[SDF_FRAME_SIZE];
static uint8_t  out_buf[SDF_FRAME_SIZE];
static uint8_t  hdr_buf[SDF_FRAME_SIZE];

/* ECG: 250 muestras alineadas a múltiplos de 250 */
static bool     ecg_open;
static uint32_t ecg_frame_no;
static uint32_t ecg_frame_t;
static uint8_t  ecg_frame_flags;
static uint32_t ecg_expected_idx;      /* índice que seguiría sin pérdidas (en ERROR no avanza: el hueco se marca) */
static uint32_t ecg_total_end;         /* último índice producido +1 (total_samples del cierre) */
static int64_t  ecg_last_ms;

/* Presión: acumulador de hasta SD_PRS_GROUPS_PER_FRAME grupos (STORAGE_PRS_FRAME_PAIRS pares). La trama se
 * escribe llena, o parcial al fin del ciclo, ante un salto de índice o tras SD_PARTIAL_FLUSH_MS sin datos. */
static uint16_t prs_dc[STORAGE_PRS_FRAME_PAIRS];
static uint16_t prs_ac[STORAGE_PRS_FRAME_PAIRS];
static unsigned prs_n;
static uint32_t prs_idx0;
static uint32_t prs_next_idx;          /* idx0 que seguiría sin pérdidas */
static uint32_t prs_t;
static uint8_t  prs_flags;             /* SD_FLAG_* de la trama en armado */
static bool     prs_cont_valid;        /* hay un ciclo en curso cuyo idx se puede comparar (false al empezar y al terminar) */
static int64_t  prs_last_ms;

/* Eventos pendientes de escribir (agrupados). En ERROR se acumulan acá hasta que la SD vuelva. */
static struct sdf_event evt_pend[SDF_EVENTS_PER_FRAME];
static unsigned evt_pend_n;
static uint32_t evt_pend_first;        /* contador del primero */
static int64_t  evt_pend_ms;           /* cuándo entró el primero */
static bool     evt_urgent;            /* hay eventos por escribir y sincronizar ya */
static bool     evt_flushing;
static uint32_t evt_lost;

static bool published_rec, published_err, published_valid;

#ifdef CONFIG_HOLTER_TEST
/* Latencia de escritura (PROTOCOLO_VALIDACION.md §4): desde que se encoló el ítem que COMPLETÓ la trama hasta que
 * fs_write la dejó escrita. Solo tramas completas de ECG (250 muestras) y de presión (llena o fin de ciclo): las
 * parciales por hueco o por tiempo esperan a propósito y no son atraso del almacenamiento. Solo el hilo SD. */
static uint32_t cur_item_enq;          /* t_enq del ítem de datos que se está procesando */
static bool     ecg_done;
static uint32_t ecg_done_enq;
static bool     prs_done;
static uint32_t prs_done_enq;
#endif

static void feed_wdt(void)
{
	watchdog_feed_checkpoint(WATCHDOG_CHECKPOINT_STORAGE);
}

/* Operación lenta CONOCIDA de la tarjeta (inicializarla, montarla, leer el espacio libre —en FAT32 puede
 * recorrer toda la FAT—, cerrarla, borrar): el watchdog le da hasta SD_SLOW_OP_GRACE_MS en vez de los 3 s
 * normales. Termina sola cuando el hilo vuelve a su lazo (sd_slow_end en storage_sd_thread). */
#define SD_SLOW_OP_GRACE_MS 20000

static void sd_slow_begin(void)
{
	watchdog_checkpoint_grace(WATCHDOG_CHECKPOINT_STORAGE, SD_SLOW_OP_GRACE_MS);
}

static void sd_slow_end(void)
{
	watchdog_checkpoint_grace(WATCHDOG_CHECKPOINT_STORAGE, 0U);
}

/* 1 = el supervisor declaró colgado a este hilo (storage_sd_on_hang) y ya publicó el error; el hilo, si
 * vuelve a responder, republica su estado real. */
static atomic_t hang_reported;

/* ------------------------------------------------------------------------
 *  Alimentación del bus SPI y del CS
 * ------------------------------------------------------------------------ */
static void sd_hw_power_down(void)
{
	const int rc = pm_device_action_run(spi_dev, PM_DEVICE_ACTION_SUSPEND);

	if (rc != 0 && rc != -EALREADY) {
		LOG_WRN("spi1: no se pudo suspender (rc=%d)", rc);
	}
	(void)gpio_pin_configure(sd_cs.port, sd_cs.pin, GPIO_DISCONNECTED);
}

static void sd_hw_power_up(void)
{
	/* CS en alto (inactivo) ANTES de dar reloj a la tarjeta. */
	(void)gpio_pin_configure_dt(&sd_cs, GPIO_OUTPUT_INACTIVE);

	const int rc = pm_device_action_run(spi_dev, PM_DEVICE_ACTION_RESUME);

	if (rc != 0 && rc != -EALREADY) {
		LOG_WRN("spi1: no se pudo reanudar (rc=%d)", rc);
	}
}

/* ------------------------------------------------------------------------
 *  Estado hacia el resto del sistema. Los bits de Slow_Telemetry (grabando, error de SD) se derivan
 *  del estado y se publican solo al cambiar. OPENING y CLOSING no publican: no son ni "grabando" ni
 *  "error", y así un reintento fallido en ERROR no hace parpadear el bit.
 * ------------------------------------------------------------------------ */
static void publish_derived(void)
{
	if (sd_state == SD_OPENING || sd_state == SD_CLOSING) {
		return;
	}

	const bool rec = (sd_state == SD_RECORDING);
	const bool err = (sd_state == SD_ERROR);

	if (published_valid && rec == published_rec && err == published_err) {
		return;
	}
	published_valid = true;
	published_rec = rec;
	published_err = err;

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.sd_recording = rec;
	g_telemetry.sd_error = err;
	k_mutex_unlock(&g_telemetry_mutex);
	ble_gatt_request_slow_telemetry();
}

static void set_state(sd_state_t s)
{
	sd_state = s;
	publish_derived();
	atomic_set(&pub_avail, (s == SD_RECORDING && file_open) ? 1 : 0);
	if (s != SD_RECORDING) {
		sync_active = false;   /* sin archivo legible no hay histórico que servir */
	}
}

/* Cierra archivo, desmonta y desinicializa el disco (para poder reinicializarlo tras cortar VCC).
 * No toca SPI/CS. Tolera cualquier estado intermedio (mejor esfuerzo). */
static void teardown_fs(void)
{
	sd_slow_begin();
	if (file_open) {
		(void)fs_sync(&data_file);
		(void)fs_close(&data_file);
		file_open = false;
	}
	feed_wdt();
	if (fs_mounted) {
		(void)fs_unmount(&mount);
		fs_mounted = false;
	}
	feed_wdt();
	(void)disk_access_ioctl(DISK_NAME, DISK_IOCTL_CTRL_DEINIT, NULL);
}

/* ------------------------------------------------------------------------
 *  Eventos pendientes
 * ------------------------------------------------------------------------ */
static bool frame_write(const uint8_t *f);

/* Escribe los eventos pendientes en una trama. Los deja pendientes si la escritura falla. */
static void flush_events(void)
{
	if (evt_pend_n == 0U || evt_flushing || !file_open ||
	    (sd_state != SD_RECORDING && sd_state != SD_CLOSING)) {
		return;
	}

	evt_flushing = true;
	sdf_build_events(out_buf, evt_pend[0].t, evt_pend_first, evt_pend, evt_pend_n);
	if (frame_write(out_buf)) {
		evt_pend_n = 0;
	}
	evt_flushing = false;
}

/* Agrega un evento a la trama pendiente. Si la trama se llena y se puede escribir, la escribe antes. */
static void evt_append(uint8_t kind, uint8_t code, uint32_t t, const int16_t *v)
{
	if (evt_pend_n >= SDF_EVENTS_PER_FRAME) {
		flush_events();
		if (evt_pend_n >= SDF_EVENTS_PER_FRAME) {   /* no se pudo escribir (ERROR o reentrada) */
			evt_lost++;
			return;
		}
	}
	if (evt_pend_n == 0U) {
		evt_pend_first = event_counter;
		evt_pend_ms = k_uptime_get();
	}
	struct sdf_event *e = &evt_pend[evt_pend_n++];

	e->t = t;
	e->kind = kind;
	e->code = code;
	for (int k = 0; k < 3; k++) {
		e->v[k] = (v != NULL) ? v[k] : 0;
	}
	event_counter++;
}

static void do_sync(void)
{
	if (file_open) {
		(void)fs_sync(&data_file);
	}
	last_sync_ms = k_uptime_get();
}

/* Evento interno de la SD (kind SDF_EVT_SD o SDF_EVT_RESET). */
static void evt_internal(uint8_t kind, uint8_t code, int16_t v0)
{
	const int16_t v[3] = { v0, 0, 0 };

	evt_append(kind, code, rtc_time_now_unix(), v);
}

/* ------------------------------------------------------------------------
 *  Fallas: ERROR
 * ------------------------------------------------------------------------ */
static void enter_error(const char *why)
{
	LOG_ERR("SD: %s (etapa %u, rc=%d, intentos %u); la monitorización sigue sin registro (reintento cada %d s)",
		why, (unsigned)fail_stage, fail_rc, (unsigned)open_attempt, SD_RETRY_MS / 1000);
	teardown_fs();
	ecg_open = false;      /* la trama parcial se pierde: el salto de idx lo deja a la vista */
	prs_n = 0;
	set_state(SD_ERROR);
	last_retry_ms = k_uptime_get();
	retry_now = false;
	{
		/* Queda en RAM hasta que la SD vuelva: etapa del fallo (sd_fail_stage_t, 0 = escritura), código de
		 * retorno e intentos de apertura. */
		const int16_t v[3] = { (int16_t)fail_stage, (int16_t)CLAMP(fail_rc, -32767, 32767),
				       (int16_t)open_attempt };

		evt_append(SDF_EVT_SD, SDF_SD_ERROR, rtc_time_now_unix(), v);
	}
	alarm_manager_raise(ALM_FALLA_SD);
}

/* ------------------------------------------------------------------------
 *  Escritura de tramas
 * ------------------------------------------------------------------------ */
static bool open_session_file(bool reopen);

/* Escribe UNA trama de 512 B verificando rc == 512. Un reintento inmediato en la misma posición (si se
 * escribió algo a medias, se vuelve al sector anterior). false si ambos fallan. */
static bool raw_write(const uint8_t *f)
{
	for (int attempt = 0; attempt < 2; attempt++) {
		const int64_t t0 = k_uptime_get();
		const int rc = fs_write(&data_file, f, SDF_FRAME_SIZE);
		const uint32_t lat = (uint32_t)(k_uptime_get() - t0);

		if (lat > max_latency_ms) {
			max_latency_ms = lat;
		}
		if (rc == SDF_FRAME_SIZE) {
			file_pos += SDF_FRAME_SIZE;
			/* Índice prioritario: todo lo que no es ECG (encabezado, presión, eventos, cierre). */
			if ((f[1] >> 4) != SDF_TYPE_ECG) {
				if (prio_n < SD_PRIO_INDEX_MAX) {
					prio_index[prio_n++] = frames_written;
				} else {
					prio_overflow = true;
				}
				atomic_set(&pub_prio, (atomic_val_t)(prio_n | (prio_overflow ? 0x10000 : 0)));
			}
			frames_written++;
			atomic_set(&pub_frames, (atomic_val_t)frames_written);
			return true;
		}
		write_errors++;
		LOG_WRN("fs_write rc=%d (intento %d)", rc, attempt + 1);
		if (rc == -ENOSPC || (rc >= 0 && rc < SDF_FRAME_SIZE)) {
			disk_full = true;   /* FatFs devuelve una escritura corta cuando no queda espacio */
			return false;
		}
		if (attempt == 0 && fs_seek(&data_file, (off_t)file_pos, FS_SEEK_SET) != 0) {
			return false;
		}
	}
	return false;
}

/* Escribe una trama ya cerrada (CRC puesto) con la política de errores del plan §5.6: reintento
 * inmediato; si falla, cierre forzado y reapertura (archivo nuevo, hasta SD_REOPEN_MAX veces) donde se
 * reescribe esta misma trama; si no, ERROR. Tarjeta llena va directo a ERROR (nunca se borra nada). */
static bool frame_write(const uint8_t *f)
{
	if (!file_open) {
		return false;
	}
	if (raw_write(f)) {
		return true;
	}
	if (in_recovery) {
		return false;   /* la reapertura en curso se encarga de escalar */
	}
	if (disk_full) {
		enter_error("tarjeta llena");
		return false;
	}

	in_recovery = true;
	for (int tries = 1; tries <= SD_REOPEN_MAX; tries++) {
		LOG_WRN("SD: error de escritura; cierre forzado y reapertura (%d/%d)", tries, SD_REOPEN_MAX);
		teardown_fs();
		feed_wdt();
		file_seq++;   /* el archivo nuevo es otro archivo de la misma sesión */
		if (open_session_file(true) && raw_write(f)) {
			/* Constancia en el archivo nuevo; se escribe en cuanto el hilo vuelve al lazo. */
			evt_internal(SDF_EVT_RESET, SDF_RESET_SD_ERROR, 0);
			evt_internal(SDF_EVT_SD, SDF_SD_REOPENED, (int16_t)tries);
			evt_urgent = true;
			last_sync_ms = k_uptime_get();
			in_recovery = false;
			return true;
		}
		if (disk_full) {
			break;
		}
	}
	in_recovery = false;
	enter_error("la escritura sigue fallando tras reabrir");
	return false;
}

static void flush_ecg(void)
{
	if (!ecg_open) {
		return;
	}
	ecg_open = false;
	sdf_finish(frame_buf, SDF_TYPE_ECG, ecg_frame_flags, ecg_frame_t, ecg_frame_no * SDF_ECG_PER_FRAME);

	const bool ok = frame_write(frame_buf);

#ifdef CONFIG_HOLTER_TEST
	if (ok && ecg_done) {
		test_instr_sd_frame(SDF_TYPE_ECG, k_cycle_get_32() - ecg_done_enq);
	}
	ecg_done = false;
#else
	(void)ok;
#endif
}

static void flush_prs(void)
{
	if (prs_n > 0U) {
		const unsigned n = prs_n;

		prs_n = 0;
		sdf_build_pressure(out_buf, prs_flags, prs_t, prs_idx0, n, prs_dc, prs_ac);

		const bool ok = frame_write(out_buf);

#ifdef CONFIG_HOLTER_TEST
		if (ok && prs_done) {
			test_instr_sd_frame(SDF_TYPE_PRESSURE, k_cycle_get_32() - prs_done_enq);
		}
#else
		(void)ok;
#endif
	}
#ifdef CONFIG_HOLTER_TEST
	prs_done = false;
#endif
}

/* ------------------------------------------------------------------------
 *  Ensamblado de tramas desde los ítems de las colas
 * ------------------------------------------------------------------------ */
static bool can_write(void)
{
	return file_open && (sd_state == SD_RECORDING || sd_state == SD_CLOSING);
}

static void handle_ecg(const data_item_t *it)
{
	const uint32_t idx = it->idx;
	const uint32_t frame_no = idx / SDF_ECG_PER_FRAME;
	const unsigned pos = idx % SDF_ECG_PER_FRAME;

	if (ecg_open && frame_no != ecg_frame_no) {
		flush_ecg();
		if (!can_write()) {
			return;
		}
	}
	if (!ecg_open) {
		sdf_ecg_begin(frame_buf);
		ecg_open = true;
		ecg_frame_no = frame_no;
		ecg_frame_t = it->t;
		ecg_frame_flags = 0;
	}
	if (idx != ecg_expected_idx) {
		ecg_frame_flags |= SD_FLAG_GAP;   /* bloque descartado en la ISR o por cola llena: hueco previo */
	}
	ecg_frame_flags |= (it->flags & (SD_FLAG_SETTLING | SD_FLAG_TIME_INVALID | SD_FLAG_LEADOFF));
	sdf_ecg_put(frame_buf, pos, it->u.ecg, it->n);
	ecg_expected_idx = idx + it->n;
	ecg_last_ms = k_uptime_get();

	if (pos + it->n >= SDF_ECG_PER_FRAME) {
#ifdef CONFIG_HOLTER_TEST
		ecg_done = true;   /* este ítem completó la trama */
		ecg_done_enq = cur_item_enq;
#endif
		flush_ecg();
	}
}

static void handle_pressure(const data_item_t *it)
{
	/* Trama en armado que no admite este grupo: salto de índice (muestra perdida) o trama llena. */
	if (prs_n > 0U && (it->idx != prs_next_idx || (prs_n + it->n) > STORAGE_PRS_FRAME_PAIRS)) {
#ifdef CONFIG_HOLTER_TEST
		if (it->idx == prs_next_idx) {
			prs_done = true;   /* sin hueco: la trama quedó completa porque este grupo ya no cabe */
			prs_done_enq = cur_item_enq;
		}
#endif
		flush_prs();
		if (!can_write()) {
			return;
		}
	}
	if (prs_n == 0U) {
		prs_idx0 = it->idx;
		prs_t = it->t;
		prs_flags = it->flags & SD_FLAG_TIME_INVALID;
		if (prs_cont_valid && it->idx != prs_next_idx) {
			prs_flags |= SD_FLAG_GAP;   /* faltan muestras antes de esta trama, dentro del mismo ciclo */
		}
	}
	for (uint8_t i = 0; i < it->n && prs_n < STORAGE_PRS_FRAME_PAIRS; i++) {
		prs_dc[prs_n] = it->u.prs.dc[i];
		prs_ac[prs_n] = it->u.prs.ac[i];
		prs_n++;
	}
	/* idx en unidades de 250 Hz: muestras de 50 Hz consecutivas distan SAADC_NIBP_DECIMATION. */
	prs_next_idx = it->idx + (uint32_t)it->n * SAADC_NIBP_DECIMATION;
	prs_cont_valid = true;
	prs_last_ms = k_uptime_get();
	if (prs_n >= STORAGE_PRS_FRAME_PAIRS) {
#ifdef CONFIG_HOLTER_TEST
		prs_done = true;   /* este grupo llenó la trama */
		prs_done_enq = cur_item_enq;
#endif
		flush_prs();
	}
}

/* Fin de un ciclo de presión: escribe la trama parcial con su n. Ya llegaron todos los grupos del ciclo (misma
 * cola, orden FIFO). El ciclo siguiente empieza sin compararse con éste. */
static void handle_pressure_end(void)
{
	if (can_write()) {
#ifdef CONFIG_HOLTER_TEST
		prs_done = true;   /* la marca de fin completó la trama parcial del ciclo */
		prs_done_enq = cur_item_enq;
#endif
		flush_prs();
	}
	prs_cont_valid = false;
}

static void handle_data(const data_item_t *it)
{
#ifdef CONFIG_HOLTER_TEST
	cur_item_enq = it->t_enq;
#endif
	if (it->type == DATA_PRS_END) {
		handle_pressure_end();
		return;
	}
	if (it->type == DATA_ECG) {
		ecg_total_end = it->idx + it->n;
	}

	if (sd_state == SD_ERROR) {
		/* Se cuenta; no se reintenta por bloque. */
		if (it->type == DATA_ECG) {
			in_error_ecg++;
		} else {
			in_error_prs++;
		}
		return;
	}
	if (!can_write()) {
		return;               /* IDLE u OPENING sin archivo: se descarta */
	}
	if (it->type == DATA_ECG) {
		handle_ecg(it);
	} else if (it->type == DATA_PRS) {
		handle_pressure(it);
	}
}

static void handle_event(const event_item_t *it)
{
	if (sd_state == SD_IDLE) {
		return;
	}
	evt_append(it->kind, it->code, it->t, it->v);
	if (it->critical != 0U && can_write()) {
		/* Alarma, ACK, resultado NIBP, falla: se escribe junto con lo pendiente y se sincroniza. */
		flush_events();
		if (can_write()) {
			do_sync();
		}
	}
}

/* ------------------------------------------------------------------------
 *  Apertura del archivo de la sesión
 * ------------------------------------------------------------------------ */
static void fill_header_info(struct sdf_header_info *h)
{
	memset(h, 0, sizeof(*h));
	(void)hwinfo_get_device_id(h->device_id, sizeof(h->device_id));
	h->session_id = sess_start_epoch;
	h->start_epoch = sess_start_epoch;
	h->time_source = sess_time_ok ? SDF_TIME_BLE_RTC_OK : SDF_TIME_BLE_ONLY;
	h->fs_hz = ECG_SAMPLE_RATE_HZ;
	h->adc_bits = ADC_RESOLUTION_BITS;
	h->channel_mask = SDF_CH_ECG | (IS_ENABLED(CONFIG_HOLTER_ENABLE_NIBP) ? (SDF_CH_PRS_DC | SDF_CH_PRS_AC) : 0);
	h->uv_per_code_x1000 = (uint32_t)(((uint64_t)ADC_FULL_SCALE_MV * 1000ULL * 1000ULL) /
					  (uint64_t)(ADC_MAX_CODE + 1));
	h->prs_fs_hz = NIBP_SAMPLE_RATE_HZ;
	h->thr[0] = (uint16_t)g_thresholds.hr_tachy_bpm;
	h->thr[1] = (uint16_t)g_thresholds.hr_brady_bpm;
	h->thr[2] = (uint16_t)g_thresholds.sbp_high_mmhg;
	h->thr[3] = (uint16_t)g_thresholds.dbp_high_mmhg;
	h->thr[4] = (uint16_t)g_thresholds.sbp_low_mmhg;
	h->thr[5] = (uint16_t)g_thresholds.batt_low_pct;
	h->fw[0] = HOLTER_FW_MAJOR;
	h->fw[1] = HOLTER_FW_MINOR;
	h->fw[2] = HOLTER_FW_PATCH;
	h->battery_pct = sess_battery;
	h->free_mb = last_free_mb;
	h->file_seq = file_seq;
	/* Recta del sensor de presión VIGENTE al abrir el archivo (Modo Técnico, nvs_thresholds.c). */
	h->prs_zero_mv_x100 = (uint32_t)(g_tech.cal_zero_mv * 100.0f + 0.5f);
	h->prs_mv_per_mmhg_x10000 = (uint32_t)(nvs_tech_mv_per_mmhg() * 10000.0f + 0.5f);
	h->prs_ac_gain_x100 = (uint16_t)(NIBP_AC_GAIN_NOMINAL * 100.0f + 0.5f);
	h->prs_hw_cut_x10 = (uint16_t)(NIBP_HW_CUT_MMHG * 10.0f + 0.5f);
}

/* Inicializa el disco, monta, crea YYMMDDnn.BIN, lee el espacio libre y escribe el encabezado.
 * true si quedó listo para grabar. No cambia el estado ni escribe eventos: lo hace quien la llama.
 * `reopen` solo se usa en el log. Escribe con raw_write (sin escalamiento): el llamador escala. */
static bool open_session_file(bool reopen)
{
	sd_slow_begin();
	sd_hw_power_up();
	feed_wdt();
	disk_full = false;
	fail_stage = SD_FAIL_NONE;
	fail_rc = 0;

	int rc = disk_access_init(DISK_NAME);

	if (rc != 0) {
		LOG_WRN("disk_access_init rc=%d (¿sin tarjeta, sin alimentación o sin respuesta SPI?)", rc);
		fail_stage = SD_FAIL_DISK_INIT;
		fail_rc = rc;
		return false;
	}
	feed_wdt();

	rc = fs_mount(&mount);
	if (rc != 0 && rc != -EBUSY) {
		LOG_WRN("fs_mount rc=%d (¿tarjeta sin formato FAT16/FAT32?)", rc);
		fail_stage = SD_FAIL_MOUNT;
		fail_rc = rc;
		return false;
	}
	fs_mounted = true;
	feed_wdt();

	rtc_datetime_t dt;
	char path[40];
	bool found = false;

	rtc_epoch_to_datetime(sess_start_epoch, &dt);
	for (int nn = 1; nn <= SD_FILE_MAX_SEQ; nn++) {
		struct fs_dirent ent;

		snprintf(path, sizeof(path), MOUNT_POINT "/%02u%02u%02u%02d.BIN",
			 (unsigned)(dt.year % 100U), (unsigned)dt.month, (unsigned)dt.day, nn);
		if (fs_stat(path, &ent) == -ENOENT) {
			found = true;
			break;
		}
	}
	if (!found) {
		LOG_WRN("SD: ya existen %d archivos de ese día", SD_FILE_MAX_SEQ);
		fail_stage = SD_FAIL_NAME;
		fail_rc = -EEXIST;
		return false;
	}
	feed_wdt();

	/* Espacio libre (el encabezado lo informa; con poco espacio se avisa pero se deja grabar). */
	last_free_mb = 0xFFFFFFFFUL;

	struct fs_statvfs sv;

	if (fs_statvfs(MOUNT_POINT, &sv) == 0) {
		last_free_mb = (uint32_t)(((uint64_t)sv.f_bfree * sv.f_frsize) / (1024ULL * 1024ULL));
	}
	low_space = (last_free_mb != 0xFFFFFFFFUL) && (last_free_mb < SD_MIN_FREE_MB);
	feed_wdt();

	fs_file_t_init(&data_file);

	/* Lectura y escritura con el MISMO handle: el histórico (sync_service) lee tramas ya escritas y vuelve al
	 * final. No se abre un segundo handle: FatFs con bloqueo de archivos lo rechazaría. */
	rc = fs_open(&data_file, path, FS_O_CREATE | FS_O_RDWR);
	if (rc != 0) {
		LOG_WRN("fs_open(%s) rc=%d", path, rc);
		fail_stage = SD_FAIL_OPEN;
		fail_rc = rc;
		return false;
	}
	file_open = true;
	file_pos = 0;
	frames_written = 0;
	prio_n = 0;
	prio_overflow = false;
	atomic_set(&pub_prio, 0);
	atomic_set(&pub_frames, 0);
	atomic_set(&pub_session, (atomic_val_t)sess_start_epoch);
	atomic_set(&pub_file_seq, (atomic_val_t)file_seq);

	struct sdf_header_info h;

	fill_header_info(&h);
	sdf_build_header(hdr_buf, sess_start_epoch, &h);
	if (!raw_write(hdr_buf)) {
		LOG_WRN("SD: no se pudo escribir el encabezado");
		fail_stage = SD_FAIL_HEADER;
		fail_rc = -EIO;
		return false;
	}
	(void)fs_sync(&data_file);
	last_sync_ms = k_uptime_get();
	LOG_INF("microSD montada%s, archivo %s abierto (libre: %u MB)", reopen ? " (reapertura)" : "",
		path, (unsigned)last_free_mb);
	return true;
}

/* OPENING: abre la sesión o reabre desde ERROR. En la apertura inicial (after_error = false) un fallo no pasa
 * directo a ERROR: se programa otro intento completo dentro de SD_OPEN_RETRY_MS (housekeeping), hasta
 * SD_OPEN_ATTEMPTS. Mientras tanto el estado sigue en OPENING: el bit de error de Slow_Telemetry no se publica,
 * los bloques de datos esperan en su cola (4,8 s; lo que no entra se cuenta como perdido) y los eventos en RAM. */
static void begin_recording(bool after_error)
{
	if (after_error || open_attempt == 0U) {
		set_state(SD_OPENING);
	}
	ecg_open = false;
	prs_n = 0;
	if (after_error) {
		file_seq++;   /* cada reapertura es un archivo nuevo de la misma sesión */
	}
	open_attempt++;

	if (open_session_file(false)) {
		if (open_attempt > 1U) {
			LOG_INF("SD: abierta al intento %u de %u", (unsigned)open_attempt, (unsigned)SD_OPEN_ATTEMPTS);
		}
		open_attempt = 0;
		set_state(SD_RECORDING);
		if (after_error) {
			evt_internal(SDF_EVT_RESET, SDF_RESET_SD_ERROR, 0);   /* «reinicio por error» */
			evt_internal(SDF_EVT_SD, SDF_SD_RECOVERED, 0);
		}
		if (low_space) {
			LOG_WRN("SD: poco espacio libre (%u MB)", (unsigned)last_free_mb);
			evt_internal(SDF_EVT_SD, SDF_SD_LOW_SPACE,
				     (int16_t)MIN(last_free_mb, 32767U));
			alarm_manager_raise(ALM_FALLA_SD);   /* se levanta pero se deja grabar */
		} else {
			alarm_manager_clear(ALM_FALLA_SD);
		}
		evt_urgent = (evt_pend_n > 0U);
	} else if (after_error) {
		/* Reintento fallido: sigue en ERROR, sin nueva alarma ni nuevo evento. */
		file_seq--;   /* el archivo no llegó a existir */
		open_attempt = 0;
		teardown_fs();
		set_state(SD_ERROR);
		last_retry_ms = k_uptime_get();
		LOG_WRN("SD: reapertura fallida (etapa %u, rc=%d); próximo intento en %d s", (unsigned)fail_stage,
			fail_rc, SD_RETRY_MS / 1000);
	} else if (sd_state != SD_ERROR) {   /* frame_write ya pudo haber pasado a ERROR */
		/* Apertura inicial fallida: deinit completo (la tarjeta se reinicializa desde cero en el próximo
		 * intento, con el SPI suspendido y reanudado) y nuevo intento, salvo que se agotaron. */
		teardown_fs();
		sd_hw_power_down();
		if (open_attempt < SD_OPEN_ATTEMPTS) {
			LOG_WRN("SD: apertura fallida (intento %u de %u, etapa %u, rc=%d); se reintenta en %d ms",
				(unsigned)open_attempt, (unsigned)SD_OPEN_ATTEMPTS, (unsigned)fail_stage, fail_rc,
				SD_OPEN_RETRY_MS);
			open_retry_at_ms = k_uptime_get() + SD_OPEN_RETRY_MS;
		} else {
			enter_error("no se pudo abrir el archivo de la sesión");
			open_attempt = 0;
		}
	}
}

static void begin_session(const cmd_item_t *c)
{
	sess_start_epoch = c->t;
	sess_time_ok = (c->time_ok != 0U);
	sess_battery = c->arg;
	write_errors = 0;
	max_latency_ms = 0;
	event_counter = 0;
	evt_pend_n = 0;
	evt_urgent = false;
	evt_lost = 0;
	ecg_expected_idx = 0;
	ecg_total_end = 0;
	prs_next_idx = 0;
	prs_cont_valid = false;
	in_error_ecg = 0;
	in_error_prs = 0;
	dropped_ecg_base = (uint32_t)atomic_get(&drop_ecg);
	dropped_prs_base = (uint32_t)atomic_get(&drop_prs);
	dropped_evt_base = (uint32_t)atomic_get(&drop_evt);
	file_seq = 0;
	open_attempt = 0;
	sync_active = false;
	begin_recording(false);
}

/* ------------------------------------------------------------------------
 *  Cierre de la sesión (CLOSING)
 * ------------------------------------------------------------------------ */
static void process_queues(unsigned max_data);

/* Contadores de la trama de cierre: pérdidas por tipo, ciclos de presión (PRS-6), tensión mínima del pack y
 * esperas agotadas del SAADC. */
static void fill_close_info(struct sdf_close_info *c, uint8_t reason)
{
	memset(c, 0, sizeof(*c));
	c->end_epoch = rtc_time_now_unix();
	c->reason = reason;
	c->total_samples = ecg_total_end;
	c->frames = frames_written;
	c->write_errors = write_errors;
	c->max_latency_ms = max_latency_ms;

	c->dropped_ecg = ((uint32_t)atomic_get(&drop_ecg) - dropped_ecg_base) + in_error_ecg;
	c->dropped_prs = ((uint32_t)atomic_get(&drop_prs) - dropped_prs_base) + in_error_prs;
	c->dropped_events = ((uint32_t)atomic_get(&drop_evt) - dropped_evt_base) + evt_lost;
	c->dropped_blocks = c->dropped_ecg + c->dropped_prs;

	nibp_cycle_stats_t ns;

	nibp_control_get_stats(&ns);   /* con NIBP desactivado devuelve ceros */
	c->prs_valid_day = ns.day_valid;
	c->prs_total_day = ns.day_total;
	c->prs_valid_night = ns.night_valid;
	c->prs_total_night = ns.night_total;
	c->cyc_skipped_guard = ns.skipped_guard;
	c->cyc_skipped_late = ns.skipped_late;
	c->cyc_aborted = ns.aborted;
	c->cyc_retries = ns.retries;
	for (unsigned i = 0; i < SDF_FAULT_SLOTS; i++) {
		c->aborted_by_fault[i] = ns.faults[i];
	}
	c->safety_aborts = ns.safety_aborts;

	const float pack_v = battery_monitor_min_pack_v();

	c->min_pack_mv = isnan(pack_v) ? SDF_NO_PACK_MV : (uint16_t)CLAMP(pack_v * 1000.0f + 0.5f, 0.0f, 65534.0f);

	saadc_stream_stats_t ss;

	saadc_stream_get_stats(&ss);
	c->saadc_hw_timeouts = (uint16_t)MIN(ss.hw_timeouts, (uint32_t)UINT16_MAX);
}

static void end_session(uint8_t reason)
{
	sd_slow_begin();
	set_state(SD_CLOSING);

	/* Vacía lo que alcanzó a encolarse, completa las tramas parciales y escribe lo pendiente. */
	process_queues(2U * STORAGE_QUEUE_ITEMS);
	feed_wdt();
	flush_ecg();
	flush_prs();
	flush_events();

	if (file_open) {   /* sigue abierto si no hubo error que lo cerrara */
		struct sdf_close_info c;

		fill_close_info(&c, reason);
		sdf_build_close(out_buf, c.end_epoch, &c);
		(void)raw_write(out_buf);
		do_sync();
		LOG_INF("SD: sesión cerrada (tramas=%u, muestras=%u, perdidos: ECG=%u presión=%u eventos=%u, "
			"errores=%u, escritura máx.=%u ms)", (unsigned)frames_written, (unsigned)c.total_samples,
			(unsigned)c.dropped_ecg, (unsigned)c.dropped_prs, (unsigned)c.dropped_events,
			(unsigned)write_errors, (unsigned)max_latency_ms);
	} else if (evt_pend_n > 0U) {
		LOG_WRN("SD: sin archivo al cerrar; %u eventos sin escribir", evt_pend_n);
	}

	atomic_set(&pub_avail, 0);
	sync_active = false;
	k_msgq_purge(&sync_q);
	teardown_fs();
	sd_hw_power_down();
	ecg_open = false;
	prs_n = 0;
	evt_pend_n = 0;
	open_attempt = 0;
	evt_urgent = false;
	retry_now = false;
	atomic_set(&accepting, 0);
	/* Lo que quedó en las colas (productores rezagados) se descarta. */
	k_msgq_purge(&data_q);
	k_msgq_purge(&evt_q);
	if (evt_lost > 0U) {
		LOG_WRN("SD: %u eventos perdidos en la sesión (trama llena sin poder escribir)", (unsigned)evt_lost);
	}
	set_state(SD_IDLE);
}

/* ------------------------------------------------------------------------
 *  Histórico (SINCRONIZACION_HISTORICO.md): lectura de tramas ya escritas para el Nodo
 *
 *  Corre en el hilo SD (único dueño del archivo) DESPUÉS de las colas y los temporizadores, y solo si la
 *  cola de datos está casi vacía: la grabación de la sesión siempre manda. Lee mientras haya lugar en la cola
 *  hacia BLE (a lo sumo SD_SYNC_QUEUE_FRAMES por vuelta). En orden: UN solo fs_seek de ida y uno de vuelta al
 *  final del archivo (file_pos), porque en FatFs cada seek recorre la cadena de clusters. Prioritario: las
 *  tramas del índice (presión, eventos, encabezado, cierre) con un seek por trama.
 *  Lee con el mismo handle de escritura: ve también lo escrito y aún no sincronizado.
 * ------------------------------------------------------------------------ */
static void sync_service(void)
{
	if (!sync_active) {
		return;
	}
	if (!can_write() || sd_state != SD_RECORDING) {
		sync_active = false;
		return;
	}
	if (k_msgq_num_used_get(&data_q) > SD_SYNC_MAX_DATA_BACKLOG || k_msgq_num_free_get(&sync_q) == 0U) {
		return;   /* la escritura va primero, o el envío BLE todavía no consume */
	}

	/* En orden: un solo seek y lectura secuencial. Prioritario: las tramas del índice no son consecutivas (un
	 * seek por trama, son pocas: ~1 de cada 60). */
	bool positioned = false;

	while (sync_next < sync_end && k_msgq_num_free_get(&sync_q) > 0U) {
		const uint32_t frame = sync_prio ? prio_index[sync_next] : sync_next;

		if ((sync_prio || !positioned) &&
		    fs_seek(&data_file, (off_t)frame * SDF_FRAME_SIZE, FS_SEEK_SET) != 0) {
			sync_read_errors++;
			sync_active = false;
			break;
		}
		positioned = true;

		const ssize_t rc = fs_read(&data_file, sync_buf.data, SDF_FRAME_SIZE);

		if (rc != SDF_FRAME_SIZE) {
			sync_read_errors++;
			LOG_WRN("SD: lectura del histórico falló (trama %u, rc=%d)", (unsigned)frame, (int)rc);
			sync_active = false;
			break;
		}
		sync_buf.tag = sync_tag;
		sync_buf.frame = frame;
		sync_buf.rank = sync_prio ? sync_next : STORAGE_SYNC_RANK_NONE;
		if (k_msgq_put(&sync_q, &sync_buf, K_NO_WAIT) != 0) {
			break;
		}
		sync_next++;
		feed_wdt();
	}
	/* De vuelta al final: la próxima escritura continúa donde iba. */
	if (positioned && fs_seek(&data_file, (off_t)file_pos, FS_SEEK_SET) != 0) {
		/* No debería ocurrir; si ocurre, la próxima escritura fallará y la política de errores reabre. */
		LOG_ERR("SD: no se pudo volver al final del archivo tras leer el histórico");
	}
	if (sync_next >= sync_end) {
		sync_active = false;
	}
}

/* ------------------------------------------------------------------------
 *  Borrado de la tarjeta (en Reposo, pedido por el Nodo)
 * ------------------------------------------------------------------------ */
static bool is_holter_file(const char *name)
{
	const size_t n = strlen(name);

	return n > 4U && (name[n - 4] == '.') &&
	       ((name[n - 3] | 0x20) == 'b') && ((name[n - 2] | 0x20) == 'i') && ((name[n - 1] | 0x20) == 'n');
}

/* Monta, borra los .BIN de la raíz y desmonta. Solo los .BIN: otros archivos que alguien haya copiado a la tarjeta
 * se respetan. Se leen de a ERASE_BATCH nombres y se borran con el directorio cerrado (FatFs no garantiza el
 * recorrido si se borra mientras se lee), hasta que no quede ninguno. */
#define ERASE_BATCH 8
static void erase_card(void)
{
	static char names[ERASE_BATCH][40];
	char path[56];

	erase_files = 0U;
	erase_free_mb = 0U;
	if (sd_state != SD_IDLE) {
		erase_rc = -EBUSY;
		return;
	}
	sd_slow_begin();
	sd_hw_power_up();
	feed_wdt();
	erase_rc = disk_access_init(DISK_NAME);
	if (erase_rc != 0) {
		LOG_WRN("Borrado: disk_access_init rc=%d", erase_rc);
		erase_rc = -EIO;
		goto out;
	}
	feed_wdt();
	erase_rc = fs_mount(&mount);
	if (erase_rc != 0 && erase_rc != -EBUSY) {
		LOG_WRN("Borrado: fs_mount rc=%d", erase_rc);
		erase_rc = -EIO;
		goto out;
	}
	erase_rc = 0;
	fs_mounted = true;

	while (erase_files < SD_ERASE_MAX_FILES) {
		struct fs_dir_t dir;
		struct fs_dirent ent;
		unsigned n = 0U;

		fs_dir_t_init(&dir);
		if (fs_opendir(&dir, MOUNT_POINT) != 0) {
			erase_rc = -EIO;
			break;
		}
		while (n < ERASE_BATCH && fs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
			if (ent.type == FS_DIR_ENTRY_FILE && is_holter_file(ent.name) && strlen(ent.name) < sizeof(names[0])) {
				strcpy(names[n++], ent.name);
			}
		}
		(void)fs_closedir(&dir);
		if (n == 0U) {
			break;   /* no quedan .BIN */
		}
		for (unsigned i = 0; i < n; i++) {
			snprintf(path, sizeof(path), MOUNT_POINT "/%.39s", names[i]);
			const int rc = fs_unlink(path);

			if (rc != 0) {
				LOG_WRN("Borrado: fs_unlink(%s) rc=%d", path, rc);
				erase_rc = -EIO;
				goto done;
			}
			erase_files++;
			sd_slow_begin();   /* cada borrado renueva el plazo (un directorio grande tarda en leerse) */
		}
	}
done:
	{
		struct fs_statvfs sv;

		if (fs_statvfs(MOUNT_POINT, &sv) == 0) {
			erase_free_mb = (uint32_t)(((uint64_t)sv.f_bfree * sv.f_frsize) / (1024ULL * 1024ULL));
		}
	}
out:
	teardown_fs();
	sd_hw_power_down();
}

/* ------------------------------------------------------------------------
 *  Hilo de almacenamiento
 * ------------------------------------------------------------------------ */
static void handle_cmd(const cmd_item_t *c)
{
	switch (c->type) {
	case CMD_OPEN:
		if (sd_state == SD_IDLE) {
			begin_session(c);
		} else {
			LOG_WRN("SD: OPEN ignorado (estado %d)", (int)sd_state);
		}
		break;
	case CMD_CLOSE:
		if (sd_state == SD_IDLE) {
			atomic_set(&accepting, 0);
		} else {
			end_session(c->arg);
		}
		k_sem_give(&close_done_sem);
		break;
	case CMD_RETRY:
		if (sd_state == SD_ERROR) {
			retry_now = true;
		}
		break;
	case CMD_SYNC:
		/* Un pedido nuevo reemplaza al anterior (el Nodo pide de a un lote). Lo que ya estaba leído en la cola
		 * hacia BLE se descarta: lleva la etiqueta vieja. */
		k_msgq_purge(&sync_q);
		if (sd_state == SD_RECORDING && file_open && c->prio != 0U && c->t < prio_n) {
			sync_active = true;
			sync_prio = true;
			sync_next = c->t;
			sync_end = MIN(c->t + c->n, (uint32_t)prio_n);
			sync_tag = c->arg;
		} else if (sd_state == SD_RECORDING && file_open && c->prio == 0U && c->t < frames_written) {
			sync_active = true;
			sync_prio = false;
			sync_next = c->t;
			sync_end = MIN(c->t + c->n, frames_written);
			sync_tag = c->arg;
		} else {
			sync_active = false;
		}
		break;
	case CMD_SYNC_CANCEL:
		sync_active = false;
		k_msgq_purge(&sync_q);
		break;
	case CMD_ERASE:
		erase_card();
		k_sem_give(&erase_done_sem);
		break;
	default:
		break;
	}
}

/* Procesa eventos (todos) y hasta max_data bloques de datos. Mientras se reintenta la apertura (OPENING) los datos
 * se dejan en su cola (STORAGE_QUEUE_ITEMS = 4,8 s de colchón): al abrir se graban, y el comienzo de la sesión no se
 * pierde por una tarjeta lenta en inicializar. */
static void process_queues(unsigned max_data)
{
	static event_item_t e_it;
	static data_item_t d_it;

	if (sd_state == SD_OPENING) {
		max_data = 0;
	}

	while (k_msgq_get(&evt_q, &e_it, K_NO_WAIT) == 0) {
		handle_event(&e_it);
		feed_wdt();
	}
	for (unsigned i = 0; i < max_data && k_msgq_get(&data_q, &d_it, K_NO_WAIT) == 0; i++) {
		handle_data(&d_it);
		if ((i & 3U) == 3U) {
			feed_wdt();
		}
	}
}

/* Tareas periódicas del hilo (se llama en cada vuelta del lazo): tramas parciales, eventos agrupados,
 * fs_sync cada 5 s y el reintento de reapertura en ERROR. Separada del lazo para poder probarla en el PC. */
static void housekeeping(int64_t now)
{
	if (sd_state == SD_RECORDING) {
		if (evt_urgent) {
			evt_urgent = false;
			flush_events();
			if (sd_state == SD_RECORDING) {
				do_sync();
			}
		}
		if (sd_state == SD_RECORDING && prs_n > 0U && (now - prs_last_ms) > SD_PARTIAL_FLUSH_MS) {
			flush_prs();   /* fin de un ciclo de presión: trama parcial con su n */
		}
		if (sd_state == SD_RECORDING && ecg_open && (now - ecg_last_ms) > SD_PARTIAL_FLUSH_MS) {
			flush_ecg();
		}
		if (sd_state == SD_RECORDING && evt_pend_n > 0U && (now - evt_pend_ms) >= SD_EVENT_GROUP_MS) {
			flush_events();
		}
		if (sd_state == SD_RECORDING && (now - last_sync_ms) >= SD_SYNC_PERIOD_MS) {
			do_sync();
		}
	} else if (sd_state == SD_OPENING && open_attempt > 0U && now >= open_retry_at_ms) {
		begin_recording(false);   /* siguiente intento de la apertura inicial */
	} else if (sd_state == SD_ERROR && (retry_now || (now - last_retry_ms) >= SD_RETRY_MS)) {
		retry_now = false;
		last_retry_ms = now;
		begin_recording(true);
	}
}

static void storage_sd_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	static cmd_item_t c_it;
	struct k_poll_event ev[3] = {
		K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_MSGQ_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, &cmd_q, 0),
		K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_MSGQ_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, &evt_q, 0),
		K_POLL_EVENT_STATIC_INITIALIZER(K_POLL_TYPE_MSGQ_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY, &data_q, 0),
	};

	for (;;) {
		for (int i = 0; i < 3; i++) {
			ev[i].state = K_POLL_STATE_NOT_READY;
		}

		/* En OPENING no se espera por la cola de datos (se la deja llenar, ver process_queues): si no, k_poll
		 * volvería al instante en cada vuelta y el hilo giraría en vacío hasta el próximo intento. */
		int64_t wait_ms = sync_active ? SD_SYNC_POLL_MS : 500;

		if (sd_state == SD_OPENING && open_attempt > 0U) {
			wait_ms = CLAMP(open_retry_at_ms - k_uptime_get(), 1, 500);
		}
		(void)k_poll(ev, (sd_state == SD_OPENING) ? 2 : 3, K_MSEC(wait_ms));

		/* 1) Comandos primero: un CLOSE o un OPEN no esperan detrás de los datos. */
		while (k_msgq_get(&cmd_q, &c_it, K_NO_WAIT) == 0) {
			handle_cmd(&c_it);
			feed_wdt();
		}

		/* 2) Eventos (todos) y un lote acotado de datos, para volver a mirar los comandos. */
		process_queues(8U);

		/* 3) Temporizadores. */
		housekeeping(k_uptime_get());

		/* 4) Histórico hacia el Nodo, con lo que sobre (prioridad mínima dentro del hilo). */
		sync_service();

		/* De vuelta en el lazo: termina cualquier plazo de operación lenta (y marca latido). */
		sd_slow_end();

		/* El supervisor nos dio por colgados y publicó error de SD: ya respondemos, se republica el estado real
		 * (la alarma 0x17 queda hasta la próxima apertura correcta, como cualquier falla de la SD). */
		if (atomic_cas(&hang_reported, 1, 0)) {
			LOG_WRN("SD: el hilo de almacenamiento volvió a responder");
			published_valid = false;
			publish_derived();
			atomic_set(&pub_avail, (sd_state == SD_RECORDING && file_open) ? 1 : 0);
		}
	}
}

void storage_sd_init(void)
{
	if (!device_is_ready(spi_dev) || !gpio_is_ready_dt(&sd_cs)) {
		LOG_ERR("SD: SPI o CS no disponibles; sin almacenamiento");
		return;
	}

	sd_hw_power_down();   /* Reposo: VCC apagado, SPI suspendido y CS desconectado */

	k_thread_create(&storage_tid, storage_stack, STORAGE_STACK_SIZE,
			storage_sd_thread, NULL, NULL, NULL,
			PRIO_STORAGE_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&storage_tid, "storage_sd");
	LOG_INF("SD: hilo de almacenamiento listo (un archivo por sesión, único dueño del archivo)");
}

/* La llama el supervisor del watchdog (otro hilo) cuando este hilo dejó de responder durante una sesión. No toca
 * el archivo ni el estado del hilo: solo deja de ofrecer el histórico y publica el error. */
void storage_sd_on_hang(void)
{
	atomic_set(&pub_avail, 0);
	atomic_set(&hang_reported, 1);
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.sd_recording = false;
	g_telemetry.sd_error = true;
	k_mutex_unlock(&g_telemetry_mutex);
	alarm_manager_raise(ALM_FALLA_SD);
	ble_gatt_request_slow_telemetry();
}

/* ------------------------------------------------------------------------
 *  API de los productores y de la sesión
 * ------------------------------------------------------------------------ */
bool storage_open(uint32_t start_epoch, bool time_ok, uint8_t battery_pct)
{
	const cmd_item_t c = {
		.type = CMD_OPEN,
		.time_ok = time_ok ? 1U : 0U,
		.arg = battery_pct,
		.t = start_epoch,
	};

	atomic_set(&accepting, 1);
	if (k_msgq_put(&cmd_q, &c, K_MSEC(200)) != 0) {
		atomic_set(&accepting, 0);
		LOG_ERR("SD: no se pudo encolar OPEN");
		return false;
	}
	return true;
}

bool storage_close(uint8_t reason, uint32_t timeout_ms)
{
	const cmd_item_t c = { .type = CMD_CLOSE, .arg = reason };

	k_sem_reset(&close_done_sem);
	if (k_msgq_put(&cmd_q, &c, K_MSEC(500)) != 0) {
		LOG_ERR("SD: no se pudo encolar CLOSE");
		return false;
	}
	return k_sem_take(&close_done_sem, K_MSEC(timeout_ms)) == 0;
}

int storage_erase_all(uint32_t timeout_ms, uint32_t *files, uint32_t *free_mb)
{
	const cmd_item_t c = { .type = CMD_ERASE };

	k_sem_reset(&erase_done_sem);
	if (k_msgq_put(&cmd_q, &c, K_MSEC(500)) != 0) {
		return -EBUSY;
	}
	if (k_sem_take(&erase_done_sem, K_MSEC(timeout_ms)) != 0) {
		return -ETIMEDOUT;
	}
	if (files) {
		*files = erase_files;
	}
	if (free_mb) {
		*free_mb = erase_free_mb;
	}
	return erase_rc;
}

bool storage_retry(void)
{
	const cmd_item_t c = { .type = CMD_RETRY };

	return k_msgq_put(&cmd_q, &c, K_NO_WAIT) == 0;
}

void storage_sync_info(storage_sync_info_t *out)
{
	out->avail = atomic_get(&pub_avail) != 0;
	out->session_id = (uint32_t)atomic_get(&pub_session);
	out->file_seq = (uint8_t)atomic_get(&pub_file_seq);
	out->frames = (uint32_t)atomic_get(&pub_frames);

	const uint32_t p = (uint32_t)atomic_get(&pub_prio);

	out->prio_count = (uint16_t)(p & 0xFFFFU);
	out->prio_overflow = (p & 0x10000U) != 0U;
}

int storage_sync_request(uint32_t session_id, uint8_t file_seq_req, uint32_t start, uint16_t count, uint8_t tag,
			 bool prio)
{
	storage_sync_info_t in;

	storage_sync_info(&in);
	if (!in.avail) {
		return -EBUSY;
	}
	if (session_id != in.session_id || file_seq_req != in.file_seq) {
		return -ENOENT;
	}
	if (start >= (prio ? (uint32_t)in.prio_count : in.frames) || count == 0U) {
		return -ERANGE;
	}

	const cmd_item_t c = {
		.type = CMD_SYNC,
		.arg = tag,
		.prio = prio ? 1U : 0U,
		.t = start,
		.n = MIN((uint32_t)count, (uint32_t)SD_SYNC_MAX_FRAMES_PER_REQ),
	};

	return (k_msgq_put(&cmd_q, &c, K_NO_WAIT) == 0) ? 0 : -EBUSY;
}

void storage_sync_cancel(void)
{
	const cmd_item_t c = { .type = CMD_SYNC_CANCEL };

	(void)k_msgq_put(&cmd_q, &c, K_NO_WAIT);
}

int storage_sync_get(storage_sync_frame_t *out, k_timeout_t timeout)
{
	return k_msgq_get(&sync_q, out, timeout);
}

int storage_put_ecg(uint32_t t_unix, uint32_t idx, uint8_t flags, const uint16_t *s, uint8_t n)
{
	/* Único productor: el hilo de Análisis. El ítem es estático para no cargar su pila. */
	static data_item_t it;

	if (atomic_get(&accepting) == 0 || s == NULL || n == 0U || n > STORAGE_ECG_BLOCK_MAX) {
		return 0;
	}
	it.type = DATA_ECG;
	it.flags = flags;
	it.n = n;
	it.t = t_unix;
	it.idx = idx;
	memcpy(it.u.ecg, s, (size_t)n * sizeof(uint16_t));
#ifdef CONFIG_HOLTER_TEST
	it.t_enq = k_cycle_get_32();
#endif
	if (k_msgq_put(&data_q, &it, K_NO_WAIT) != 0) {
		(void)atomic_inc(&drop_ecg);
		return -ENOSPC;
	}
	return 0;
}

int storage_put_pressure(uint32_t t_unix, uint32_t idx0, const uint16_t *dc, const uint16_t *ac, uint8_t n)
{
	/* Único productor: el hilo NIBP. */
	static data_item_t it;

	if (atomic_get(&accepting) == 0 || dc == NULL || ac == NULL || n == 0U || n > STORAGE_PRS_BLOCK_MAX) {
		return 0;
	}
	it.type = DATA_PRS;
	it.flags = rtc_time_programmed() ? 0U : SD_FLAG_TIME_INVALID;
	it.n = n;
	it.t = t_unix;
	it.idx = idx0;
	memcpy(it.u.prs.dc, dc, (size_t)n * sizeof(uint16_t));
	memcpy(it.u.prs.ac, ac, (size_t)n * sizeof(uint16_t));
#ifdef CONFIG_HOLTER_TEST
	it.t_enq = k_cycle_get_32();
#endif
	if (k_msgq_put(&data_q, &it, K_NO_WAIT) != 0) {
		(void)atomic_inc(&drop_prs);
		return -ENOSPC;
	}
	return 0;
}

int storage_put_pressure_end(void)
{
	/* Único productor: el hilo NIBP (el mismo de storage_put_pressure). */
	static data_item_t end_it;

	if (atomic_get(&accepting) == 0) {
		return 0;
	}
	end_it.type = DATA_PRS_END;
	end_it.n = 0;
#ifdef CONFIG_HOLTER_TEST
	end_it.t_enq = k_cycle_get_32();
#endif
	if (k_msgq_put(&data_q, &end_it, K_NO_WAIT) != 0) {
		(void)atomic_inc(&drop_prs);
		return -ENOSPC;
	}
	return 0;
}

int storage_put_event(uint8_t kind, uint8_t code, uint32_t t_unix, const int16_t v[3], bool critical)
{
	event_item_t it = {
		.t = t_unix,
		.kind = kind,
		.code = code,
		.critical = critical ? 1U : 0U,
	};

	if (atomic_get(&accepting) == 0) {
		return 0;   /* sin sesión: no hay dónde registrarlo */
	}
	for (int k = 0; k < 3; k++) {
		it.v[k] = (v != NULL) ? v[k] : 0;
	}
	if (k_msgq_put(&evt_q, &it, K_NO_WAIT) != 0) {
		(void)atomic_inc(&drop_evt);
		return -ENOSPC;
	}
	return 0;
}

void storage_get_stats(storage_stats_t *out)
{
	out->data_used = (uint8_t)k_msgq_num_used_get(&data_q);
	out->data_max_items = STORAGE_QUEUE_ITEMS;
	out->evt_used = (uint8_t)k_msgq_num_used_get(&evt_q);
	out->evt_max_items = STORAGE_EVENT_QUEUE_ITEMS;
	out->dropped_ecg = (uint32_t)atomic_get(&drop_ecg);
	out->dropped_prs = (uint32_t)atomic_get(&drop_prs);
	out->dropped_data = out->dropped_ecg + out->dropped_prs;
	out->dropped_events = (uint32_t)atomic_get(&drop_evt);
	out->dropped_in_error = in_error_ecg + in_error_prs;
}

#else /* !CONFIG_HOLTER_ENABLE_SD : stubs */

void storage_sd_init(void)
{
	LOG_INF("SD: almacenamiento en microSD DESACTIVADO (CONFIG_HOLTER_ENABLE_SD=n): "
		"sin hilo, sin SPI, sin sistema de archivos; pines SPI sin salida");
}

bool storage_open(uint32_t start_epoch, bool time_ok, uint8_t battery_pct)
{
	ARG_UNUSED(start_epoch);
	ARG_UNUSED(time_ok);
	ARG_UNUSED(battery_pct);
	return true;
}

bool storage_close(uint8_t reason, uint32_t timeout_ms)
{
	ARG_UNUSED(reason);
	ARG_UNUSED(timeout_ms);
	return true;
}

bool storage_retry(void)
{
	return true;
}

void storage_sd_on_hang(void)
{
}

int storage_erase_all(uint32_t timeout_ms, uint32_t *files, uint32_t *free_mb)
{
	ARG_UNUSED(timeout_ms);
	if (files) {
		*files = 0U;
	}
	if (free_mb) {
		*free_mb = 0U;
	}
	return -ENODEV;   /* sin almacenamiento compilado no hay tarjeta que borrar */
}

int storage_put_ecg(uint32_t t_unix, uint32_t idx, uint8_t flags, const uint16_t *s, uint8_t n)
{
	ARG_UNUSED(t_unix);
	ARG_UNUSED(idx);
	ARG_UNUSED(flags);
	ARG_UNUSED(s);
	ARG_UNUSED(n);
	return 0;
}

int storage_put_pressure(uint32_t t_unix, uint32_t idx0, const uint16_t *dc, const uint16_t *ac, uint8_t n)
{
	ARG_UNUSED(t_unix);
	ARG_UNUSED(idx0);
	ARG_UNUSED(dc);
	ARG_UNUSED(ac);
	ARG_UNUSED(n);
	return 0;
}

int storage_put_pressure_end(void)
{
	return 0;
}

int storage_put_event(uint8_t kind, uint8_t code, uint32_t t_unix, const int16_t v[3], bool critical)
{
	ARG_UNUSED(kind);
	ARG_UNUSED(code);
	ARG_UNUSED(t_unix);
	ARG_UNUSED(v);
	ARG_UNUSED(critical);
	return 0;
}

void storage_get_stats(storage_stats_t *out)
{
	memset(out, 0, sizeof(*out));
}

void storage_sync_info(storage_sync_info_t *out)
{
	memset(out, 0, sizeof(*out));
}

int storage_sync_request(uint32_t session_id, uint8_t file_seq, uint32_t start, uint16_t count, uint8_t tag,
			 bool prio)
{
	ARG_UNUSED(prio);
	ARG_UNUSED(session_id);
	ARG_UNUSED(file_seq);
	ARG_UNUSED(start);
	ARG_UNUSED(count);
	ARG_UNUSED(tag);
	return -ENOTSUP;
}

void storage_sync_cancel(void)
{
}

int storage_sync_get(storage_sync_frame_t *out, k_timeout_t timeout)
{
	ARG_UNUSED(out);
	k_sleep(timeout);
	return -EAGAIN;
}

#endif /* CONFIG_HOLTER_ENABLE_SD */
