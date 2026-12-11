#ifndef STORAGE_SD_H_
#define STORAGE_SD_H_

#include <stdint.h>
#include <stdbool.h>
#include "app_config.h"
#include "sd_format.h"
#include <zephyr/kernel.h>

/* ============================================================================
 *  storage_sd.h — Hilo de Almacenamiento SD (EMB-1, EMB-2, EMB-3, ALM-5). Plan MCU §5.
 *
 *  Un archivo por sesión: /SD:/YYMMDDnn.BIN, con el formato de tramas de 512 B de sd_format.h.
 *
 *  PRINCIPIO: el hilo SD es el ÚNICO dueño del archivo y del sistema de archivos. Los demás módulos
 *  le envían datos y comandos por colas con las funciones tipadas de abajo; nadie más toca FatFs.
 *  No hay mutex de archivo ni cola genérica de ítems: cada productor tiene su función tipada.
 *
 *  Entradas del hilo (esperadas juntas con k_poll):
 *    - cola de DATOS  (STORAGE_QUEUE_ITEMS ítems): bloques de ECG crudo y de presión DC/AC.
 *    - cola de EVENTOS (STORAGE_EVENT_QUEUE_ITEMS ítems de 16 B): separada para que una alarma o un
 *      resultado NIBP no quede detrás de bloques de ECG ni se pierda con la cola de datos llena.
 *    - cola de COMANDOS (OPEN, CLOSE, RETRY).
 *
 *  Máquina de estados:  IDLE -> OPENING -> RECORDING -> CLOSING -> IDLE,  más ERROR.
 *    IDLE       VCC apagado, SPI suspendido, CS desconectado. Lo que llega se descarta.
 *    OPENING    init del disco, mount, nombre YYMMDDnn.BIN, encabezado, fs_sync, espacio libre.
 *    RECORDING  ensamblado y escritura de tramas.
 *    CLOSING    vacía las colas, completa tramas parciales, cierre, sync, close, unmount.
 *    ERROR      tarjeta ausente / llena / escritura fallida: la monitorización sigue, se levanta 0x17,
 *               los bloques se descartan y se cuentan, y cada SD_RETRY_MS se intenta reabrir (archivo
 *               nuevo con su encabezado y un evento de reinicio por error).
 *
 *  Con CONFIG_HOLTER_ENABLE_SD=n las funciones no hacen nada y devuelven 0 (sin hilo, sin SPI).
 * ============================================================================ */

/* Bloque de ECG: hasta ECG_SAMPLES_PER_PACKET muestras CRUDAS (código ADC). `idx` es el índice de la
 * primera muestra desde el inicio de la sesión y lo asigna el productor: un bloque perdido deja un
 * salto de idx que mide exactamente cuántas muestras faltan. */
#define STORAGE_ECG_BLOCK_MAX   ECG_SAMPLES_PER_PACKET

/* Grupo de presión: hasta SD_PRESSURE_ITEM_SAMPLES (10) pares DC/AC de 50 Hz = 200 ms. `idx0` en unidades
 * de 250 Hz (paso SAADC_NIBP_DECIMATION entre muestras consecutivas). El hilo SD acumula hasta
 * SD_PRS_GROUPS_PER_FRAME (12) grupos en una trama (2.4 s) y escribe la trama PARCIAL, con su `n`, al
 * recibir la marca de fin de ciclo (storage_put_pressure_end) o ante un salto de índice. */
#define STORAGE_PRS_BLOCK_MAX   SD_PRESSURE_ITEM_SAMPLES
#define STORAGE_PRS_FRAME_PAIRS (SD_PRS_GROUPS_PER_FRAME * SD_PRESSURE_ITEM_SAMPLES)

_Static_assert(STORAGE_PRS_FRAME_PAIRS <= SDF_PRS_PER_FRAME, "una trama de presión admite hasta 124 pares");

void storage_sd_init(void);

/* ---- Ciclo de vida (comandos al hilo SD) ---------------------------------------------------------- */

/* OPEN: abre el archivo de la sesión. ASÍNCRONO: no espera el montaje (hasta ~1.5 s; mientras tanto los
 * bloques de ECG esperan en la cola de datos). `start_epoch` es la hora local ya programada, `time_ok`
 * indica si el DS3231 quedó verificado y `battery_pct` es la última carga conocida (BATTERY_NO_DATA si
 * no hay). false si no se pudo encolar el comando. */
bool storage_open(uint32_t start_epoch, bool time_ok, uint8_t battery_pct);

/* CLOSE: cierra el archivo y apaga la SD. `reason` es SD_STOP_* (telemetry.h). Espera hasta timeout_ms
 * a que termine; devuelve false si se agotó (la SD quedará cerrándose en segundo plano). */
bool storage_close(uint8_t reason, uint32_t timeout_ms);

/* Aviso del supervisor del watchdog: el hilo SD no responde durante una sesión (p. ej. tarjeta colgada).
 * Publica el error de SD (bit de Slow_Telemetry y alarma 0x17) y deja de ofrecer el histórico; el
 * monitoreo sigue. Si el hilo vuelve a responder, republica su estado real. */
void storage_sd_on_hang(void);

/* RETRY: pide un intento inmediato de reapertura si el hilo está en ERROR (p. ej. se reinsertó la
 * tarjeta). Sin efecto en otros estados. */
bool storage_retry(void);

/* Borra los registros del Holter (archivos .BIN de la raíz) de la microSD. Solo con la SD sin sesión (IDLE) y con
 * VCC ya encendido (lo hace session.c). Bloquea hasta timeout_ms. 0 = OK; -EBUSY hay una sesión abierta; -EIO la
 * tarjeta no inicializó o no montó, o falló un borrado; -ETIMEDOUT. files: borrados; free_mb: libres al terminar. */
int storage_erase_all(uint32_t timeout_ms, uint32_t *files, uint32_t *free_mb);

/* ---- Productores (no bloquean; devuelven 0 si el ítem quedó encolado o fue descartado a propósito) --- */

/* ECG: `n` <= STORAGE_ECG_BLOCK_MAX muestras crudas. Copia los datos: el llamador puede reusar `s`. */
int storage_put_ecg(uint32_t t_unix, uint32_t idx, uint8_t flags, const uint16_t *s, uint8_t n);

/* Presión: `n` <= STORAGE_PRS_BLOCK_MAX pares DC/AC. Copia los datos. Único productor: el hilo NIBP. */
int storage_put_pressure(uint32_t t_unix, uint32_t idx0, const uint16_t *dc, const uint16_t *ac, uint8_t n);

/* Fin de un ciclo de presión: viaja por la MISMA cola de datos que los grupos (llega después de todos ellos),
 * hace que se escriba la trama parcial pendiente y que el comienzo del ciclo siguiente no se marque como hueco. */
int storage_put_pressure_end(void);

/* Evento (kind = SDF_EVT_*). `v` puede ser NULL (se graban ceros). `critical` = se escribe y sincroniza
 * de inmediato (alarma, ACK, resultado NIBP, falla); si es false se agrupa hasta SD_EVENT_GROUP_MS o
 * hasta llenar la trama. */
int storage_put_event(uint8_t kind, uint8_t code, uint32_t t_unix, const int16_t v[3], bool critical);

/* ---- Estadísticas (diag y cierre) -------------------------------------------------------------------- */
typedef struct {
	uint8_t  data_used, data_max_items;
	uint8_t  evt_used, evt_max_items;
	uint32_t dropped_data;    /* ítems de datos que no entraron en la cola (ECG + presión) */
	uint32_t dropped_ecg;     /* ... de ECG */
	uint32_t dropped_prs;     /* ... de presión */
	uint32_t dropped_events;  /* eventos que no entraron en la cola */
	uint32_t dropped_in_error;/* bloques descartados por el hilo mientras estaba en ERROR */
} storage_stats_t;

void storage_get_stats(storage_stats_t *out);

/* ---- Histórico hacia el Nodo (SINCRONIZACION_HISTORICO.md) -----------------------------------------------
 * El archivo en curso se identifica por (session_id, file_seq): session_id es el del encabezado (hora de
 * inicio) y file_seq cuenta los archivos de la sesión (0 el primero; +1 por cada reapertura tras un error de
 * la SD). `frames` = tramas completas de 512 B ya escritas (las únicas que se pueden pedir). Todo se lee con
 * atómicos: no toca el archivo ni toma mutex (se llama desde el armado de Slow_Telemetry). */
typedef struct {
	bool     avail;        /* archivo abierto y grabando: se pueden pedir tramas */
	uint32_t session_id;
	uint8_t  file_seq;
	uint32_t frames;
	uint16_t prio_count;   /* tramas no-ECG anotadas en el índice prioritario (rango 0..prio_count-1) */
	bool     prio_overflow;/* el índice se llenó: las tramas no-ECG posteriores llegan solo con el ECG */
} storage_sync_info_t;

#define STORAGE_SYNC_RANK_NONE 0xFFFFFFFFU   /* trama pedida en orden (no por el índice prioritario) */

/* Trama leída para el Nodo: copia exacta de la del archivo (con su CRC). */
typedef struct {
	uint8_t  tag;          /* etiqueta del pedido que la originó */
	uint8_t  rsv[3];
	uint32_t frame;        /* número de trama en el archivo (0 = encabezado) */
	uint32_t rank;         /* posición en el índice prioritario, o STORAGE_SYNC_RANK_NONE si se pidió en orden */
	uint8_t  data[SDF_FRAME_SIZE];
} storage_sync_frame_t;

void storage_sync_info(storage_sync_info_t *out);

/* Pide `count` tramas (se acota a SD_SYNC_MAX_FRAMES_PER_REQ y a lo disponible). En orden (prio = false): `start`
 * es el número de trama del archivo. Prioritario (prio = true): `start` es el RANGO en el índice de tramas no-ECG
 * y se entregan esas tramas (presión, eventos, encabezado, cierre) en el orden en que se escribieron. Reemplaza el
 * pedido anterior. 0 = aceptado; -ENOENT = otra sesión/archivo; -ERANGE = start fuera de lo disponible;
 * -EBUSY = sin archivo abierto o cola de comandos llena. Segura desde cualquier hilo (no bloquea). */
int  storage_sync_request(uint32_t session_id, uint8_t file_seq, uint32_t start, uint16_t count, uint8_t tag,
			  bool prio);
void storage_sync_cancel(void);
/* Consumidor único: el hilo de envío del histórico (ble_gatt.c). */
int  storage_sync_get(storage_sync_frame_t *out, k_timeout_t timeout);

#endif /* STORAGE_SD_H_ */
