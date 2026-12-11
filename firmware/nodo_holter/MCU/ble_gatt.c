#include "ble_gatt.h"
#include "telemetry.h"
#include "alarm_manager.h"
#include "nvs_thresholds.h"
#include "state_machine.h"
#include "rtc_time.h"
#include "session.h"
#include "storage_sd.h"
#include "app_config.h"
#include "reset_diag.h"

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/logging/log.h>
#include <string.h>

LOG_MODULE_REGISTER(ble_gatt, LOG_LEVEL_INF);

/* ============================================================
 *  UUIDs — deben coincidir con Nodo/src/holter_protocol.h
 * ============================================================ */
#define HOLTER_SVC_VAL       BT_UUID_128_ENCODE(0x9c9a0001, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
#define CHAR_SLOW_TEL_VAL    BT_UUID_128_ENCODE(0x9c9a0002, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
#define CHAR_FAST_TEL_VAL    BT_UUID_128_ENCODE(0x9c9a0003, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
#define CHAR_ALARMS_VAL      BT_UUID_128_ENCODE(0x9c9a0004, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
#define CHAR_ALARM_ACK_VAL   BT_UUID_128_ENCODE(0x9c9a0005, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
#define CHAR_THRESHOLD_VAL   BT_UUID_128_ENCODE(0x9c9a0006, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
#define CHAR_SESSION_VAL     BT_UUID_128_ENCODE(0x9c9a0007, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
/* El UUID 0008 no se usa (la hora viaja en Session_Control): queda libre para no confundir a un Nodo viejo. */
#define CHAR_SYNC_REQ_VAL    BT_UUID_128_ENCODE(0x9c9a0009, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
#define CHAR_SYNC_DATA_VAL   BT_UUID_128_ENCODE(0x9c9a000a, 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)

static struct bt_uuid_128 uuid_svc          = BT_UUID_INIT_128(HOLTER_SVC_VAL);
static struct bt_uuid_128 uuid_slow_tel     = BT_UUID_INIT_128(CHAR_SLOW_TEL_VAL);
static struct bt_uuid_128 uuid_fast_tel     = BT_UUID_INIT_128(CHAR_FAST_TEL_VAL);
static struct bt_uuid_128 uuid_alarms       = BT_UUID_INIT_128(CHAR_ALARMS_VAL);
static struct bt_uuid_128 uuid_alarm_ack    = BT_UUID_INIT_128(CHAR_ALARM_ACK_VAL);
static struct bt_uuid_128 uuid_threshold    = BT_UUID_INIT_128(CHAR_THRESHOLD_VAL);
static struct bt_uuid_128 uuid_session      = BT_UUID_INIT_128(CHAR_SESSION_VAL);
static struct bt_uuid_128 uuid_sync_req     = BT_UUID_INIT_128(CHAR_SYNC_REQ_VAL);
static struct bt_uuid_128 uuid_sync_data    = BT_UUID_INIT_128(CHAR_SYNC_DATA_VAL);

/* Los parámetros de conexión que el Holter solicita (BLE_CONN_*) y los que anuncia como preferidos
 * en el GAP (CONFIG_BT_PERIPHERAL_PREF_*, prj.conf) son el mismo dato: si se cambia uno y no el otro,
 * el Holter anunciaría una cosa y pediría otra. */
#if defined(CONFIG_BT_PERIPHERAL_PREF_MIN_INT)
BUILD_ASSERT(BLE_CONN_INTERVAL_MIN_UNITS == CONFIG_BT_PERIPHERAL_PREF_MIN_INT,
	     "BLE_CONN_INTERVAL_MIN_UNITS != CONFIG_BT_PERIPHERAL_PREF_MIN_INT (prj.conf)");
BUILD_ASSERT(BLE_CONN_INTERVAL_MAX_UNITS == CONFIG_BT_PERIPHERAL_PREF_MAX_INT,
	     "BLE_CONN_INTERVAL_MAX_UNITS != CONFIG_BT_PERIPHERAL_PREF_MAX_INT (prj.conf)");
BUILD_ASSERT(BLE_CONN_LATENCY == CONFIG_BT_PERIPHERAL_PREF_LATENCY,
	     "BLE_CONN_LATENCY != CONFIG_BT_PERIPHERAL_PREF_LATENCY (prj.conf)");
BUILD_ASSERT(BLE_CONN_TIMEOUT_UNITS == CONFIG_BT_PERIPHERAL_PREF_TIMEOUT,
	     "BLE_CONN_TIMEOUT_UNITS != CONFIG_BT_PERIPHERAL_PREF_TIMEOUT (prj.conf)");
#endif

/* Conexión activa (una sola: CONFIG_BT_MAX_CONN=1). Referencia tomada en on_connected().
 *
 * La escribe el hilo BT RX (cooperativo: connected/disconnected) y la leen los hilos de notificación
 * (preemptivos) y la workqueue del sistema. NUNCA se usa directamente fuera de los callbacks: se toma una
 * referencia con conn_get() y se libera con bt_conn_unref(). Leerla dos veces seguidas
 * ("if (default_conn) ... bt_gatt_is_subscribed(default_conn, ...)") no es seguro: si el enlace cae justo entre
 * las dos lecturas (más probable a distancia, donde los cortes son frecuentes), bt_gatt_is_subscribed() recibe
 * NULL y su __ASSERT (CONFIG_ASSERT=y) reinicia el Holter con un error fatal. */
static struct bt_conn *default_conn;
static struct k_spinlock conn_lock;

static struct bt_conn *conn_get(void)
{
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *c = (default_conn != NULL) ? bt_conn_ref(default_conn) : NULL;

	k_spin_unlock(&conn_lock, key);
	return c;
}

static bool conn_present(void)
{
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	const bool present = (default_conn != NULL);

	k_spin_unlock(&conn_lock, key);
	return present;
}

static void ble_gatt_notify_slow_telemetry(void);
static void ble_gatt_notify_fast_telemetry(void);

/* ------------------------------------------------------------
 *  Helpers de serialización Little-Endian (simétricos a los
 *  readU16LE/readU32LE/readF32LE de Nodo/src/ble_client.cpp).
 * ------------------------------------------------------------ */
static void writeU16LE(uint8_t *buf, size_t off, uint16_t v)
{
	buf[off] = (uint8_t)(v & 0xFF);
	buf[off + 1] = (uint8_t)((v >> 8) & 0xFF);
}

static void writeU32LE(uint8_t *buf, size_t off, uint32_t v)
{
	buf[off] = (uint8_t)(v & 0xFF);
	buf[off + 1] = (uint8_t)((v >> 8) & 0xFF);
	buf[off + 2] = (uint8_t)((v >> 16) & 0xFF);
	buf[off + 3] = (uint8_t)((v >> 24) & 0xFF);
}

static void writeF32LE(uint8_t *buf, size_t off, float v)
{
	uint32_t raw;

	memcpy(&raw, &v, sizeof(raw));
	writeU32LE(buf, off, raw);
}

/* ------------------------------------------------------------
 *  Callbacks de escritura remota (desde el Nodo Cuidador)
 * ------------------------------------------------------------ */
static ssize_t on_write_alarm_ack(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				   const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (len < 1) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	alarm_manager_on_ack(((const uint8_t *)buf)[0]);
	return len;
}

static ssize_t on_write_threshold(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				   const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (len != 5) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	const uint8_t *p = (const uint8_t *)buf;
	uint8_t code = p[0];
	uint32_t raw = (uint32_t)p[1] | ((uint32_t)p[2] << 8) |
		       ((uint32_t)p[3] << 16) | ((uint32_t)p[4] << 24);
	float value;

	memcpy(&value, &raw, sizeof(value));
	if (nvs_thresholds_set(code, value) != 0) {
		/* Código sin umbral ni parámetro técnico, valor con decimales, fuera de rango o que rompe el
		 * orden con su pareja: el Nodo debe enterarse. */
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	return len;
}

/* Session_Control (write): stop = 1 byte (00); start = 8 bytes (01 | año u16 | mes | día | hora | min |
 * seg, hora LOCAL); erase = 1 byte (02, borrar la microSD, solo en Reposo). Aquí solo se valida lo síncrono
 * y se acepta o rechaza; la secuencia de inicio, parada o borrado la hace el hilo de sesión (session.c). */
static ssize_t on_write_session(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				 const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (len != 1 && len != 8) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	const uint8_t *p = (const uint8_t *)buf;
	const uint8_t action = p[0];

	if (action > 0x02) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	if (action == 0x02) {   /* borrar la microSD (solo en Reposo) */
		if (len != 1) {
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		switch (session_request_erase_sd()) {
		case SESSION_REQ_OK:
			return len;
		case SESSION_REQ_NOT_IDLE:
			LOG_WRN("Session_Control borrar SD rechazado: hay un monitoreo en curso");
			return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
		default:
			return BT_GATT_ERR(ATT_ERR_BUSY);
		}
	}

	if (action == 0x00) {
		if (len != 1) {
			return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
		}
		return (session_request_stop() == SESSION_REQ_OK) ? len
								   : BT_GATT_ERR(ATT_ERR_BUSY);
	}

	/* start: debe traer la hora. */
	if (len != 8) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	const rtc_datetime_t dt = {
		.year   = (uint16_t)(p[1] | ((uint16_t)p[2] << 8)),
		.month  = p[3],
		.day    = p[4],
		.hour   = p[5],
		.minute = p[6],
		.second = p[7],
	};

	switch (session_request_start(&dt)) {
	case SESSION_REQ_OK:
		return len;
	case SESSION_REQ_BAD_TIME:
		LOG_WRN("Session_Control start: hora inválida %04u-%02u-%02u %02u:%02u:%02u",
			dt.year, dt.month, dt.day, dt.hour, dt.minute, dt.second);
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	default:
		LOG_WRN("Session_Control start rechazado: ocupado");
		return BT_GATT_ERR(ATT_ERR_BUSY);
	}
}

/* SD_Sync_Request (write): [op u8][session_id u32][file_seq u8][start u32][count u16][tag u8] = 13 B
 *   op 1 = pedir `count` tramas EN ORDEN desde la trama `start` del archivo (session_id, file_seq).
 *   op 2 = pedir `count` tramas PRIORITARIAS (no-ECG: encabezado, presión, eventos, cierre) desde el rango
 *          `start` del índice prioritario (Slow_Telemetry[29-30] dice cuántas hay).
 *   `tag` lo elige el Nodo y vuelve en cada fragmento de SD_Sync_Data: así descarta lo que quedara en vuelo de
 *   un pedido viejo. op 0 = cancelar (1 B).
 * Errores ATT: 0x0D longitud; 0x13 op desconocida, otro archivo o start fuera de lo escrito; 0x82 sin archivo
 * abierto (Reposo, SD abriendo o en error) o cola de comandos llena. */
static ssize_t on_write_sync_req(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				 const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	const uint8_t *p = (const uint8_t *)buf;

	if (len < 1) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	if (p[0] == 0x00) {
		storage_sync_cancel();
		return len;
	}
	if (p[0] != 0x01 && p[0] != 0x02) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
	if (len != 13) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	const uint32_t session = (uint32_t)p[1] | ((uint32_t)p[2] << 8) | ((uint32_t)p[3] << 16) |
				 ((uint32_t)p[4] << 24);
	const uint8_t file_seq = p[5];
	const uint32_t start = (uint32_t)p[6] | ((uint32_t)p[7] << 8) | ((uint32_t)p[8] << 16) |
			       ((uint32_t)p[9] << 24);
	const uint16_t count = (uint16_t)(p[10] | ((uint16_t)p[11] << 8));
	const uint8_t tag = p[12];

	switch (storage_sync_request(session, file_seq, start, count, tag, p[0] == 0x02)) {
	case 0:
		return len;
	case -EBUSY:
		return BT_GATT_ERR(ATT_ERR_BUSY);
	default:
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}
}

/* CCC: notify_precheck() devuelve -EACCES si el central no está suscrito, lo cual se ignora
 * silenciosamente en las funciones de notificación.
 *
 * Para Alarms sí se necesita callback: MON-5 exige reenviar las alarmas sin
 * ACK "cuando se restablece la conexión". El reenvío NO puede hacerse dentro
 * de on_connected(): en ese instante el central AÚN NO escribió el CCC, así
 * que todas las notificaciones fallarían con -EACCES y las alarmas pendientes
 * se perderían. Por eso se reenvían cuando el central se suscribe. */
static struct k_work flush_alarms_work;

static void flush_alarms_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	alarm_manager_flush_pending_on_reconnect();
}

static void slow_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(value);
	diag_ble_ccc(DIAG_NTF_SLOW, value);
}

static void fast_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	ARG_UNUSED(value);
	diag_ble_ccc(DIAG_NTF_FAST, value);
}

static void alarms_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	diag_ble_ccc(DIAG_NTF_ALARM, value);

	if (value == BT_GATT_CCC_NOTIFY) {
		k_work_submit(&flush_alarms_work); /* fuera del contexto ATT */
	}
}

BT_GATT_SERVICE_DEFINE(holter_svc,
	BT_GATT_PRIMARY_SERVICE(&uuid_svc),

	/* attrs[1..3]: Slow_Telemetry */
	BT_GATT_CHARACTERISTIC(&uuid_slow_tel.uuid, BT_GATT_CHRC_NOTIFY,
				BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(slow_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	/* attrs[4..6]: Fast_Telemetry */
	BT_GATT_CHARACTERISTIC(&uuid_fast_tel.uuid, BT_GATT_CHRC_NOTIFY,
				BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(fast_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	/* attrs[7..9]: Alarms */
	BT_GATT_CHARACTERISTIC(&uuid_alarms.uuid, BT_GATT_CHRC_NOTIFY,
				BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(alarms_ccc_changed, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),

	/* attrs[10..11]: Alarm_ACK (write) */
	BT_GATT_CHARACTERISTIC(&uuid_alarm_ack.uuid, BT_GATT_CHRC_WRITE,
				BT_GATT_PERM_WRITE, NULL, on_write_alarm_ack, NULL),

	/* attrs[12..13]: Threshold_Setup (write) */
	BT_GATT_CHARACTERISTIC(&uuid_threshold.uuid, BT_GATT_CHRC_WRITE,
				BT_GATT_PERM_WRITE, NULL, on_write_threshold, NULL),

	/* attrs[14..15]: Session_Control (write) */
	BT_GATT_CHARACTERISTIC(&uuid_session.uuid, BT_GATT_CHRC_WRITE,
				BT_GATT_PERM_WRITE, NULL, on_write_session, NULL),

	/* attrs[16..17]: SD_Sync_Request (write) */
	BT_GATT_CHARACTERISTIC(&uuid_sync_req.uuid, BT_GATT_CHRC_WRITE,
				BT_GATT_PERM_WRITE, NULL, on_write_sync_req, NULL),

	/* attrs[18..20]: SD_Sync_Data (notify) */
	BT_GATT_CHARACTERISTIC(&uuid_sync_data.uuid, BT_GATT_CHRC_NOTIFY,
				BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

/* Cada BT_GATT_CHARACTERISTIC agrega 2 attrs (decl + value) y cada
 * BT_GATT_CCC agrega 1 attr. attrs[0] es el Primary Service. */
#define ATTR_SLOW_TEL_VALUE   (&holter_svc.attrs[2])
#define ATTR_FAST_TEL_VALUE   (&holter_svc.attrs[5])
#define ATTR_ALARMS_VALUE     (&holter_svc.attrs[8])
#define ATTR_SYNC_DATA_VALUE  (&holter_svc.attrs[19])

/* ------------------------------------------------------------
 *  Advertising
 * ------------------------------------------------------------ */
static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static const struct bt_data sd[] = {
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, HOLTER_SVC_VAL),
};

/* Dos etapas (ver BLE_ADV_* en app_config.h): rápido al encender y tras cada desconexión; pasados
 * BLE_ADV_FAST_WINDOW_S sin conexión, adv_slow_work lo rearma con el intervalo lento. Nunca se detiene. */
static struct k_work_delayable adv_slow_work;

static void start_advertising(void)
{
	int rc = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	diag_event("ble_adv_start,rc=%d", rc);
	if (rc) {
		LOG_ERR("bt_le_adv_start fallo (rc=%d)", rc);
	} else {
		LOG_INF("Advertising rápido iniciado como '%s'", CONFIG_BT_DEVICE_NAME);
		k_work_reschedule(&adv_slow_work, K_SECONDS(BLE_ADV_FAST_WINDOW_S));
	}
}

static void adv_slow_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	struct bt_conn *c = conn_get();

	if (c != NULL) {
		bt_conn_unref(c);
		return;   /* se conectó mientras tanto: el advertising ya terminó solo */
	}

	static const struct bt_le_adv_param slow = BT_LE_ADV_PARAM_INIT(
		BT_LE_ADV_OPT_CONN, BLE_ADV_SLOW_INT_MIN_UNITS, BLE_ADV_SLOW_INT_MAX_UNITS, NULL);

	(void)bt_le_adv_stop();
	const int rc = bt_le_adv_start(&slow, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	diag_event("ble_adv_slow,rc=%d", rc);
	if (rc == 0) {
		LOG_INF("Advertising lento (%u-%u ms): sin conexión en %d s", BLE_ADV_SLOW_INT_MIN_UNITS * 5U / 8U,
			BLE_ADV_SLOW_INT_MAX_UNITS * 5U / 8U, BLE_ADV_FAST_WINDOW_S);
	} else if (rc != -ENOMEM) {
		/* -ENOMEM: entró una conexión justo ahora (el objeto ya está ocupado); recycled() lo rearma. Otro
		 * error: se vuelve al rápido para no quedar sin advertising. */
		LOG_ERR("advertising lento fallo (rc=%d): vuelve el rápido", rc);
		start_advertising();
	}
}

static void mtu_exchange_cb(struct bt_conn *conn, uint8_t err,
			    struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(params);

	diag_event("ble_mtu,err=%u,mtu=%u", (unsigned)err, (unsigned)bt_gatt_get_mtu(conn));
	if (err) {
		/* Sin MTU negociado, Fast_Telemetry (102 B) no cabe: se mantiene en pausa
		 * (ver att_mtu_allows) hasta que el central (Nodo) logre negociarlo. */
		LOG_WRN("Intercambio de MTU ATT fallo: err=%u (Fast_Telemetry en pausa)", err);
		return;
	}
	LOG_INF("Intercambio de MTU ATT OK: MTU=%u", bt_gatt_get_mtu(conn));
}

/* true si el ATT_MTU vigente permite notificar "payload" bytes en un solo paquete.
 * Con el MTU por defecto (23 B) el máximo es 20 B: un notify mayor NO se fragmenta, se
 * trunca, y el Nodo recibiría ECG corrupto justo al conectar. Por eso Fast_Telemetry no
 * se notifica hasta que el MTU negociado alcanza BLE_FAST_TEL_MIN_ATT_MTU. */
static bool att_mtu_allows(struct bt_conn *c, size_t payload)
{
	return (c != NULL) && ((size_t)bt_gatt_get_mtu(c) >= payload + 3U);
}

static void sync_inflight_reset(void);
static void fast_inflight_reset(void);

static void on_connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		diag_event("ble_conn_fail,err=0x%02x", (unsigned)err);
		LOG_WRN("Conexión BLE fallida (err 0x%02x)", err);
		return;
	}

	struct bt_conn *ref = bt_conn_ref(conn);
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *old = default_conn;

	default_conn = ref;
	k_spin_unlock(&conn_lock, key);
	if (old != NULL) {
		bt_conn_unref(old);   /* no debería ocurrir con BT_MAX_CONN=1 */
	}
	(void)k_work_cancel_delayable(&adv_slow_work);   /* conectado: el advertising ya se detuvo */
	sync_inflight_reset();   /* permisos perdidos con el enlace anterior (ver sync_inflight_reset) */
	fast_inflight_reset();

	/* Solicitar MTU grande (Fast_Telemetry son 102 bytes; el ATT_MTU
	 * por defecto de 23 B solo permite ~20 B de payload de notify). */
	static struct bt_gatt_exchange_params mtu_params;

	mtu_params.func = mtu_exchange_cb; /* bt_gatt_exchange_mtu() rechaza func == NULL (-EINVAL) */
	(void)bt_gatt_exchange_mtu(conn, &mtu_params);

	/* Parámetros de conexión explícitos y tolerantes al jitter de radio del Nodo
	 * (WiFi AP + BLE comparten el único radio del ESP32). Ver BLE_CONN_* en
	 * app_config.h; el central también puede imponerlos al conectar. */
	int prc = bt_conn_le_param_update(conn,
		BT_LE_CONN_PARAM(BLE_CONN_INTERVAL_MIN_UNITS, BLE_CONN_INTERVAL_MAX_UNITS,
				 BLE_CONN_LATENCY, BLE_CONN_TIMEOUT_UNITS));

	if (prc && prc != -EALREADY) {
		LOG_WRN("bt_conn_le_param_update fallo (rc=%d)", prc);
	}

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	/* Extensión de longitud de datos (DLE, 251 B por paquete de enlace): una notificación de 244 B viaja en
	 * un solo paquete en vez de ~10 de 27 B. Es lo que da caudal al histórico (SD_Sync_Data). */
	const int drc = bt_conn_le_data_len_update(conn, BT_LE_DATA_LEN_PARAM_MAX);

	if (drc && drc != -EALREADY) {
		LOG_WRN("bt_conn_le_data_len_update fallo (rc=%d)", drc);
	}
#endif

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.ble_connected = true;
	k_mutex_unlock(&g_telemetry_mutex);

	diag_ble_connected();
	LOG_INF("Nodo Cuidador conectado");

	/* MON-5: las alarmas sin ACK se retransmiten cuando el central se
	 * suscribe a Alarms (alarms_ccc_changed), no acá: todavía no puede recibirlas. */
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);
	diag_ble_disconnected(reason);

	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *old = default_conn;

	default_conn = NULL;
	k_spin_unlock(&conn_lock, key);
	if (old != NULL) {
		bt_conn_unref(old);
	}

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	g_telemetry.ble_connected = false;
	k_mutex_unlock(&g_telemetry_mutex);

	storage_sync_cancel();   /* el pedido de histórico muere con el enlace: el Nodo vuelve a pedir */
	sync_inflight_reset();
	fast_inflight_reset();

	LOG_WRN("Nodo Cuidador desconectado");
}

/* Con BT_MAX_CONN=1 el objeto de conexión sigue ocupado durante disconnected():
 * bt_le_adv_start() ahí falla con -ENOMEM (sin advertising no hay reconexión, MON-4). El
 * advertising se reanuda en recycled(), cuando el objeto ya está libre. */
static void on_recycled(void)
{
	start_advertising();
}

static void on_le_param_updated(struct bt_conn *conn, uint16_t interval,
				uint16_t latency, uint16_t timeout)
{
	ARG_UNUSED(conn);
	diag_event("ble_params,intv_x125=%u,lat=%u,tout_x10=%u", (unsigned)interval,
		   (unsigned)latency, (unsigned)timeout);
	/* interval en pasos de 1.25 ms, timeout en pasos de 10 ms. */
	LOG_INF("Parametros de conexion: intervalo=%u.%02u ms, latencia=%u, timeout=%u ms",
		(interval * 5U) / 4U, ((interval * 5U) % 4U) * 25U, latency, timeout * 10U);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = on_connected,
	.disconnected = on_disconnected,
	.recycled = on_recycled,
	.le_param_updated = on_le_param_updated,
};

/* ------------------------------------------------------------
 *  Hilo de notificación de Fast_Telemetry: se despierta apenas
 *  ecg_analysis.c completa un bloque de 50 muestras (~200 ms a
 *  250 Hz), en vez de sondear con un timer independiente.
 * ------------------------------------------------------------ */
#define BLE_FAST_STACK_SIZE 1536
K_THREAD_STACK_DEFINE(ble_fast_stack, BLE_FAST_STACK_SIZE);
static struct k_thread ble_fast_tid;

/* Fast_Telemetry NUNCA espera un buffer ATT. Fuera de la workqueue del sistema, bt_gatt_notify() espera SIN
 * PLAZO un buffer libre (bt_att_chan_create_pdu, K_FOREVER): con el enlace degradado (distancia, WiFi del Nodo)
 * los paquetes no se confirman, los buffers se llenan y este hilo quedaría bloqueado dentro de la pila BLE. Por
 * eso hay a lo sumo FAST_TEL_MAX_INFLIGHT notificaciones sin confirmar (permiso devuelto en el callback de envío); si
 * no hay permiso, el paquete se DESCARTA: el ECG en vivo vale solo si está al día, y el contador de paquete
 * (ecg_seq) ya le marca el hueco al Nodo. Con 2 de Fast + 2 del histórico (SD_SYNC_MAX_INFLIGHT) +
 * Slow/Alarms (workqueue del sistema, no esperan) los 8 buffers ATT nunca se agotan por la aplicación. */
#define FAST_TEL_MAX_INFLIGHT 2
static atomic_t fast_inflight;
static uint32_t fast_dropped;   /* paquetes descartados por enlace saturado (solo log) */

static void fast_inflight_reset(void)
{
	/* Igual que el histórico: si el enlace cae con notificaciones en vuelo, Zephyr no llama a su callback. */
	atomic_set(&fast_inflight, 0);
}

static void fast_sent_cb(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);
	if (atomic_dec(&fast_inflight) <= 0) {
		atomic_set(&fast_inflight, 0);   /* callback tardío de un enlace anterior */
	}
#ifdef CONFIG_HOLTER_DIAG
	diag_ble_ntf_done();
#endif
}

static void ble_fast_notify_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		k_sem_take(&g_ecg_packet_ready_sem, K_FOREVER);
		diag_ble_fast_submit();
		ble_gatt_notify_fast_telemetry();
	}
}

/* ------------------------------------------------------------
 *  Hilo de envío del histórico (SD_Sync_Data, SINCRONIZACION_HISTORICO.md). Prioridad MÍNIMA del sistema
 *  (PRIO_SD_SYNC_THREAD). Toma las tramas que leyó el hilo SD y las trocea según el MTU:
 *      [tag u8][trama u32 LE][offset u16 LE][rango u32 LE][datos]   (SD_SYNC_CHUNK_HDR = 11 B de cabecera)
 *  rango = posición en el índice prioritario (pedido op 2) o 0xFFFFFFFF (pedido en orden, op 1).
 *  Con MTU 247 caben 233 B por fragmento: una trama de 512 B son 3 notificaciones. A lo sumo
 *  SD_SYNC_MAX_INFLIGHT notificaciones sin confirmar (semáforo liberado en el callback de envío): así el
 *  histórico nunca ocupa todos los buffers ATT y la telemetría en vivo y las alarmas siguen pasando.
 *  Si el enlace cae o el Nodo no está suscrito, la trama se descarta: el Nodo pide de nuevo desde su
 *  primera trama faltante.
 * ------------------------------------------------------------ */
#define BLE_SYNC_STACK_SIZE 1536   /* bt_gatt_notify_cb() recorre ATT/L2CAP/conn con asserts y logs activos */
K_THREAD_STACK_DEFINE(ble_sync_stack, BLE_SYNC_STACK_SIZE);
static struct k_thread ble_sync_tid;
static K_SEM_DEFINE(sync_inflight_sem, SD_SYNC_MAX_INFLIGHT, SD_SYNC_MAX_INFLIGHT);
static storage_sync_frame_t sync_frame;   /* estático: 524 B */
static uint8_t sync_chunk[BLE_FAST_TEL_MIN_ATT_MTU > 247 ? BLE_FAST_TEL_MIN_ATT_MTU : 247];

static void sync_sent_cb(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);
	k_sem_give(&sync_inflight_sem);
}

/* Devuelve todos los permisos de notificaciones en vuelo. Si el enlace cae con notificaciones del histórico sin
 * confirmar, Zephyr NO llama a su callback (descarta el callback ATT de un bearer desconectado): cada permiso se
 * perdería, y tras SD_SYNC_MAX_INFLIGHT pérdidas el hilo de envío quedaría esperando para siempre (tras
 * reconectar el Nodo, el histórico no avanzaría más). Se llama
 * al conectar y al desconectar; un callback tardío del enlace viejo no pasa del límite (k_sem_give satura). */
static void sync_inflight_reset(void)
{
	k_sem_reset(&sync_inflight_sem);
	for (int i = 0; i < SD_SYNC_MAX_INFLIGHT; i++) {
		k_sem_give(&sync_inflight_sem);
	}
}

/* Envía una trama completa. false si hubo que abandonarla (sin enlace / sin suscripción / error). */
static bool sync_send_frame(const storage_sync_frame_t *f)
{
	uint16_t off = 0;
	uint8_t starved = 0U;

	while (off < SDF_FRAME_SIZE) {
		struct bt_conn *c = conn_get();

		if (c == NULL) {
			return false;
		}
		if (!bt_gatt_is_subscribed(c, ATTR_SYNC_DATA_VALUE, BT_GATT_CCC_NOTIFY)) {
			bt_conn_unref(c);
			return false;
		}

		const uint16_t mtu = bt_gatt_get_mtu(c);
		const uint16_t room = (mtu > 3U + SD_SYNC_CHUNK_HDR) ? (uint16_t)(mtu - 3U - SD_SYNC_CHUNK_HDR) : 0U;
		const uint16_t n = MIN((uint16_t)(SDF_FRAME_SIZE - off), MIN(room, (uint16_t)(sizeof(sync_chunk) - SD_SYNC_CHUNK_HDR)));

		if (n < 16U) {   /* MTU sin negociar: no se manda el histórico de a migajas */
			bt_conn_unref(c);
			return false;
		}
		/* A lo sumo SD_SYNC_MAX_INFLIGHT sin confirmar; si el enlace se traba, se reintenta el control. Con el
		 * enlace vivo, 4 s sin ninguna confirmación solo se explica por callbacks perdidos: se reponen. */
		if (k_sem_take(&sync_inflight_sem, K_MSEC(500)) != 0) {
			bt_conn_unref(c);
			if (++starved >= 8U) {
				starved = 0U;
				LOG_WRN("Histórico: sin confirmaciones de envío en 4 s, se reponen los permisos");
				sync_inflight_reset();
			}
			continue;
		}
		starved = 0U;
		sync_chunk[0] = f->tag;
		writeU32LE(sync_chunk, 1, f->frame);
		writeU16LE(sync_chunk, 5, off);
		writeU32LE(sync_chunk, 7, f->rank);
		memcpy(&sync_chunk[SD_SYNC_CHUNK_HDR], &f->data[off], n);

		struct bt_gatt_notify_params params = {
			.attr = ATTR_SYNC_DATA_VALUE,
			.data = sync_chunk,
			.len = (uint16_t)(SD_SYNC_CHUNK_HDR + n),
			.func = sync_sent_cb,
		};
		const int rc = bt_gatt_notify_cb(c, &params);

		bt_conn_unref(c);
		if (rc == -ENOMEM || rc == -EAGAIN) {
			k_sem_give(&sync_inflight_sem);
			k_msleep(20);   /* sin buffer ahora: la telemetría en vivo tiene prioridad */
			continue;
		}
		if (rc != 0) {
			k_sem_give(&sync_inflight_sem);
			return false;
		}
		off += n;
#if SD_SYNC_MAX_BYTES_S > 0
		k_msleep((int32_t)(((uint32_t)n * 1000U) / SD_SYNC_MAX_BYTES_S));
#endif
	}
	return true;
}

static void ble_sync_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (;;) {
		if (storage_sync_get(&sync_frame, K_FOREVER) != 0) {
			continue;
		}
		(void)sync_send_frame(&sync_frame);
	}
}

/* ------------------------------------------------------------
 *  Timer de Slow_Telemetry: 1 Hz, vía system workqueue.
 * ------------------------------------------------------------ */
static struct k_work slow_tel_work;
static volatile bool ble_ready;

void ble_gatt_request_slow_telemetry(void)
{
	if (ble_ready) {
		k_work_submit(&slow_tel_work);
	}
}
static struct k_timer slow_tel_timer;

/* Pérdida prolongada de comunicación (0x15, 10 s): solo tiene
 * sentido en una sesión activa y después de haber estado enlazado al menos
 * una vez (antes de la primera conexión el Holter opera autónomo). El
 * evento queda en RAM (y en la SD, si está activa) y se reenvía al reconectar (MON-5). */
static void comms_heartbeat_check(void)
{
	static bool ever_connected;
	static bool comms_alarm;
	static int64_t disconnected_since_ms = -1;

	if (conn_present()) {
		ever_connected = true;
		disconnected_since_ms = -1;
		if (comms_alarm) {
			alarm_manager_clear(ALM_PERDIDA_COMMS);
			comms_alarm = false;
		}
		return;
	}

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	bool session = g_telemetry.session_active;

	k_mutex_unlock(&g_telemetry_mutex);

	if (!ever_connected || !session) {
		return;
	}

	int64_t now = k_uptime_get();

	if (disconnected_since_ms < 0) {
		disconnected_since_ms = now;
	} else if (!comms_alarm && (now - disconnected_since_ms) >= HEARTBEAT_BLE_TIMEOUT_MS) {
		comms_alarm = true;
		alarm_manager_raise(ALM_PERDIDA_COMMS);
	}
}

static void slow_tel_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);
	comms_heartbeat_check();
	ble_gatt_notify_slow_telemetry();
}

static void slow_tel_timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	k_work_submit(&slow_tel_work);
}

void ble_gatt_init(void)
{
	int rc = bt_enable(NULL);

	if (rc) {
		LOG_ERR("bt_enable fallo (rc=%d)", rc);
		return;
	}

	k_work_init_delayable(&adv_slow_work, adv_slow_handler);
	start_advertising();

	k_work_init(&flush_alarms_work, flush_alarms_work_handler);
	k_work_init(&slow_tel_work, slow_tel_work_handler);
	k_timer_init(&slow_tel_timer, slow_tel_timer_handler, NULL);
	k_timer_start(&slow_tel_timer, K_SECONDS(1), K_SECONDS(1));
	ble_ready = true;

	k_thread_create(&ble_fast_tid, ble_fast_stack, BLE_FAST_STACK_SIZE,
			ble_fast_notify_thread, NULL, NULL, NULL,
			PRIO_BLE_NOTIFY_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&ble_fast_tid, "ble_fast_notify");

	k_thread_create(&ble_sync_tid, ble_sync_stack, BLE_SYNC_STACK_SIZE,
			ble_sync_thread, NULL, NULL, NULL,
			PRIO_SD_SYNC_THREAD, 0, K_NO_WAIT);
	k_thread_name_set(&ble_sync_tid, "ble_sd_sync");
}

/* Solo se notifica con el central suscrito a la característica: con la conexión abierta y el CCC
 * en 0, bt_gatt_notify() falla con -EINVAL y registraría un aviso por cada notificación. La falta
 * de suscripción se informa como -EACCES, que los llamadores ignoran. `c` es una referencia tomada con
 * conn_get() (no NULL). */
static int notify_precheck(struct bt_conn *c, const struct bt_gatt_attr *attr)
{
	if (!bt_gatt_is_subscribed(c, attr, BT_GATT_CCC_NOTIFY)) {
		return -EACCES;
	}
	return 0;
}

#ifdef CONFIG_HOLTER_DIAG
/* Notificación con callback de transmisión completada (lo que mide la latencia de envío real). */
static void ntf_sent_cb(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);
	diag_ble_ntf_done();
}
#endif

/* Tipo de notificación para el diagnóstico (solo existe con CONFIG_HOLTER_DIAG). */
#ifdef CONFIG_HOLTER_DIAG
typedef diag_ntf_t ntf_kind_t;
#define NTF_KIND(k) (k)
#else
typedef int ntf_kind_t;
#define NTF_KIND(k) 0
#endif

/* Notifica por la conexión `c` (referencia ya tomada). `func` (puede ser NULL) se llama al transmitirse. */
static int notify_on(struct bt_conn *c, ntf_kind_t kind, const struct bt_gatt_attr *attr, const void *data,
		     uint16_t len, bt_gatt_complete_func_t func)
{
	ARG_UNUSED(kind);
#ifdef CONFIG_HOLTER_DIAG
	const uint32_t t0 = k_cycle_get_32();

	if (func == NULL) {
		func = ntf_sent_cb;
	}
#endif
	struct bt_gatt_notify_params params = {
		.attr = attr,
		.data = data,
		.len = len,
		.func = func,
	};
	int rc = notify_precheck(c, attr);

	if (rc == 0) {
		rc = bt_gatt_notify_cb(c, &params);
	}
#ifdef CONFIG_HOLTER_DIAG
	diag_ble_ntf_result(kind, rc, t0);
#endif
	return rc;
}

/* Bits de Slow_Telemetry[6] a partir de las alarmas activas y el estado. Con g_telemetry_mutex
 * tomado. */
static uint8_t fault_flags_locked(void)
{
	uint8_t flags = 0;

	for (uint8_t i = 0; i < g_telemetry.active_alarm_count; i++) {
		switch (g_telemetry.active_alarms[i]) {
		case ALM_SOBREPRESION:   flags |= FAULT_BIT_OVERPRESSURE; break;
		case ALM_FALLA_ACTUADOR: flags |= FAULT_BIT_ACTUATOR;     break;
		case ALM_BATERIA_BAJA:   flags |= FAULT_BIT_LOW_BATTERY;  break;
		case ALM_MALA_CALIDAD:   flags |= FAULT_BIT_BAD_SIGNAL;   break;
		case ALM_PERDIDA_COMMS:  flags |= FAULT_BIT_COMMS_LOST;   break;
		case ALM_FALLA_SD:       flags |= FAULT_BIT_SD_FAIL;      break;
		case ALM_MANGA_PRESURIZADA: flags |= FAULT_BIT_CUFF_PRESSURIZED; break;
		default: break;
		}
	}
	if (g_telemetry.state == SYS_STATE_FAULT) {
		flags |= FAULT_BIT_SYSTEM_FAULT;
	}
	return flags;
}

uint8_t ble_gatt_fault_flags(void)
{
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	const uint8_t flags = fault_flags_locked();

	k_mutex_unlock(&g_telemetry_mutex);
	return flags;
}

static void ble_gatt_notify_slow_telemetry(void)
{
	struct bt_conn *c = conn_get();

	if (c == NULL) {
		return;
	}

	uint8_t buf[45];
	storage_sync_info_t si;

	storage_sync_info(&si);   /* atómicos: no toca el archivo */
	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	buf[0] = g_telemetry.battery_pct;
	writeU16LE(buf, 1, g_telemetry.heart_rate_bpm);
	buf[3] = g_telemetry.electrode_status;
	buf[4] = g_telemetry.pump_status;
	buf[5] = g_telemetry.valve_status;
	buf[6] = fault_flags_locked();
	writeF32LE(buf, 7, g_telemetry.sbp_mmhg);
	writeF32LE(buf, 11, g_telemetry.dbp_mmhg);
	writeF32LE(buf, 15, g_telemetry.map_mmhg);
	buf[19] = (uint8_t)((g_telemetry.session_active ? SF_SESSION : 0) |
			    (g_telemetry.time_programmed ? SF_TIME_PROG : 0) |
			    (g_telemetry.sd_recording ? SF_SD_REC : 0) |
			    (g_telemetry.sd_error ? SF_SD_ERROR : 0) |
			    (g_telemetry.ecg_settling ? SF_SETTLING : 0) |
			    (g_telemetry.session_interrupted ? SF_INTERRUPTED : 0) |
			    (g_telemetry.nibp_measuring ? SF_NIBP_MEASURING : 0) |
			    (g_telemetry.nibp_last_valid ? SF_NIBP_LAST_VALID : 0));
	buf[31] = g_telemetry.sd_erase_state;
	writeU16LE(buf, 32, g_telemetry.sd_erase_files);
	buf[36] = g_telemetry.nibp_result;
	buf[37] = g_telemetry.nibp_reason;
	writeU16LE(buf, 38, g_telemetry.nibp_seq);
	writeU16LE(buf, 40, g_telemetry.nibp_next_s);
	buf[42] = g_telemetry.start_result;
	buf[43] = g_telemetry.start_batt_pct;
	buf[44] = g_telemetry.start_seq;
	k_mutex_unlock(&g_telemetry_mutex);
	/* Histórico disponible: archivo en curso y tramas completas escritas (0/0 si no hay archivo legible). */
	writeU32LE(buf, 20, si.avail ? si.session_id : 0U);
	buf[24] = si.avail ? si.file_seq : 0U;
	writeU32LE(buf, 25, si.avail ? si.frames : 0U);
	/* Tramas en el índice prioritario (no-ECG); bit 15 = índice desbordado. */
	writeU16LE(buf, 29, si.avail ? (uint16_t)(si.prio_count | (si.prio_overflow ? 0x8000U : 0U)) : 0U);
	/* Causa del reinicio que precedió a este arranque (reset_diag.h): alimentación, watchdog (y qué hilo),
	 * error fatal (razón e hilo)... Con SF_INTERRUPTED dice POR QUÉ se cortó la sesión anterior. */
	buf[34] = reset_diag_kind();
	buf[35] = reset_diag_detail();

	/* Con el MTU por defecto (23 B) solo caben 20 B: se omite la parte del histórico (el Nodo acepta 20 B). */
	const uint16_t len = att_mtu_allows(c, sizeof(buf)) ? (uint16_t)sizeof(buf) : 20U;
	int rc = notify_on(c, NTF_KIND(DIAG_NTF_SLOW), ATTR_SLOW_TEL_VALUE, buf, len, NULL);

	bt_conn_unref(c);
	if (rc && rc != -EACCES && rc != -ENOTCONN && rc != -ENOMEM) {
		LOG_WRN("bt_gatt_notify Slow_Telemetry fallo rc=%d", rc);
	}
}

static void ble_gatt_notify_fast_telemetry(void)
{
	struct bt_conn *c = conn_get();

	if (c == NULL) {
		return;
	}

	/* No notificar Fast_Telemetry hasta tener el MTU negociado (ver att_mtu_allows). */
	if (!att_mtu_allows(c, BLE_FAST_TEL_PAYLOAD_BYTES)) {
		static uint32_t skipped;

		diag_ble_ntf_skip_mtu();

		if ((skipped++ % 25U) == 0U) { /* ~cada 5 s a 5 Hz, para no saturar el log */
			LOG_WRN("Fast_Telemetry en pausa: ATT_MTU=%u < %u",
				bt_gatt_get_mtu(c), BLE_FAST_TEL_MIN_ATT_MTU);
		}
		bt_conn_unref(c);
		return;
	}

	/* Enlace saturado (paquetes anteriores sin confirmar): se descarta este en vez de esperar. */
	if (atomic_inc(&fast_inflight) >= FAST_TEL_MAX_INFLIGHT) {
		atomic_dec(&fast_inflight);
		bt_conn_unref(c);
		if ((fast_dropped++ % 25U) == 0U) {
			LOG_WRN("Fast_Telemetry: enlace saturado, paquete descartado (%u en total)",
				(unsigned)fast_dropped);
		}
		return;
	}

	/* 50 muestras u16 LE + contador de paquete u16 LE al FINAL (los 100 primeros bytes son los mismos
	 * de siempre). Muestras y contador se leen bajo el mismo mutex para que correspondan. El Nodo
	 * detecta paquetes perdidos (en el MCU o en el aire) por el salto del contador, módulo 65536. */
	uint8_t buf[BLE_FAST_TEL_PAYLOAD_BYTES];

	k_mutex_lock(&g_telemetry_mutex, K_FOREVER);
	for (int i = 0; i < ECG_SAMPLES_PER_PACKET; i++) {
		writeU16LE(buf, i * 2, g_telemetry.ecg_fifo[i]);
	}
	writeU16LE(buf, BLE_FAST_TEL_SAMPLE_BYTES, (uint16_t)(g_telemetry.ecg_seq & 0xFFFFU));
	k_mutex_unlock(&g_telemetry_mutex);

	int rc = notify_on(c, NTF_KIND(DIAG_NTF_FAST), ATTR_FAST_TEL_VALUE, buf, sizeof(buf), fast_sent_cb);

	bt_conn_unref(c);
	if (rc != 0) {
		atomic_dec(&fast_inflight);   /* no se envió: el callback no llegará */
	}
	if (rc && rc != -EACCES && rc != -ENOTCONN && rc != -ENOMEM) {
		LOG_WRN("bt_gatt_notify Fast_Telemetry fallo rc=%d", rc);
	}
}

int ble_gatt_notify_alarm(uint8_t code)
{
	struct bt_conn *c = conn_get();

	if (c == NULL) {
		return 0;   /* se reenvía al reconectar (alarm_manager_flush_pending_on_reconnect) */
	}

	const int rc = notify_on(c, NTF_KIND(DIAG_NTF_ALARM), ATTR_ALARMS_VALUE, &code, sizeof(code), NULL);

	bt_conn_unref(c);

	if (rc == -EACCES || rc == -ENOTCONN) {
		return 0;   /* sin enlace o sin suscripción: se reenvía al suscribirse (MON-5) */
	}
	if (rc != 0 && rc != -ENOMEM && rc != -EAGAIN) {
		LOG_WRN("bt_gatt_notify Alarms fallo rc=%d", rc);
	}
	return rc;   /* -ENOMEM / -EAGAIN: transitorio, el llamador reintenta */
}

#ifdef CONFIG_HOLTER_DIAG
int ble_gatt_diag_link(diag_ble_link_t *out)
{
	memset(out, 0, sizeof(*out));
	out->rssi = DIAG_RSSI_NA;   /* el controlador del periférico no entrega RSSI de la conexión */

	struct bt_conn *c = conn_get();

	if (c == NULL) {
		return -ENOTCONN;
	}

	struct bt_conn_info info;

	if (bt_conn_get_info(c, &info) == 0 && info.type == BT_CONN_TYPE_LE) {
		out->connected = true;
		/* interval (u16, 1.25 ms) está obsoleto: interval_us es el valor en microsegundos. diag.c
		 * y los scripts siguen usando unidades de 1.25 ms. */
		out->interval = (uint16_t)(info.le.interval_us / 1250U);
		out->latency = info.le.latency;
		out->timeout = info.le.timeout;
#if defined(CONFIG_BT_USER_PHY_UPDATE)
		if (info.le.phy) {
			out->phy_tx = info.le.phy->tx_phy;
			out->phy_rx = info.le.phy->rx_phy;
		}
#endif
#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
		if (info.le.data_len) {
			out->dl_tx = info.le.data_len->tx_max_len;
			out->dl_rx = info.le.data_len->rx_max_len;
		}
#endif
		out->mtu = bt_gatt_get_mtu(c);
	}
	bt_conn_unref(c);
	return out->connected ? 0 : -ENOTCONN;
}
#endif
