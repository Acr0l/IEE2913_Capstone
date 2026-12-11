#include "banco_ble.h"
#include "banco_core.h"
#include "banco_proto.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/logging/log.h>
#include <nrfx.h>   /* NRF_FICR (dirección de fábrica) */
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(banco_ble, LOG_LEVEL_INF);

/* ---- UUID (banco_proto.h: base 9c9b00xx-330c-4a4b-93b1-6a1a2e6f0a01) ----------------------------------- */
#define UUID_VAL(lo) BT_UUID_128_ENCODE(0x9c9b0000 | (lo), 0x330c, 0x4a4b, 0x93b1, 0x6a1a2e6f0a01)
BUILD_ASSERT(BANCO_UUID_W1 == 0x330c && BANCO_UUID_W2 == 0x4a4b && BANCO_UUID_W3 == 0x93b1 &&
	     BANCO_UUID_W4 == 0x6a1a2e6f0a01ULL, "UUID del banco distinto de banco_proto.h");

static struct bt_uuid_128 uuid_svc    = BT_UUID_INIT_128(UUID_VAL(BANCO_UUID_SVC));
static struct bt_uuid_128 uuid_cmd    = BT_UUID_INIT_128(UUID_VAL(BANCO_UUID_CMD));
static struct bt_uuid_128 uuid_resp   = BT_UUID_INIT_128(UUID_VAL(BANCO_UUID_RESP));
static struct bt_uuid_128 uuid_status = BT_UUID_INIT_128(UUID_VAL(BANCO_UUID_STATUS));
static struct bt_uuid_128 uuid_stream = BT_UUID_INIT_128(UUID_VAL(BANCO_UUID_STREAM));
static struct bt_uuid_128 uuid_log    = BT_UUID_INIT_128(UUID_VAL(BANCO_UUID_LOG));

/* Notificaciones sin confirmar como máximo (CONFIG_BT_ATT_TX_COUNT = 8 en prj.conf). */
#define BANCO_BLE_INFLIGHT 6

/* ---- Conexión (una sola) ---------------------------------------------------------------------------------
 * La escriben los callbacks de conexión (hilo BT RX) y la leen el hilo núcleo y el logger: siempre se toma una
 * referencia (conn_get) y se suelta al terminar, como en ble_gatt.c. */
static struct bt_conn *cur_conn;
static struct k_spinlock conn_lock;
static K_SEM_DEFINE(inflight_sem, BANCO_BLE_INFLIGHT, BANCO_BLE_INFLIGHT);
static atomic_t dropped;

static struct bt_conn *conn_get(void)
{
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *c = (cur_conn != NULL) ? bt_conn_ref(cur_conn) : NULL;

	k_spin_unlock(&conn_lock, key);
	return c;
}

/* Si el enlace cae con notificaciones en vuelo, Zephyr no llama a su callback: se reponen los permisos. */
static void inflight_reset(void)
{
	k_sem_reset(&inflight_sem);
	for (int i = 0; i < BANCO_BLE_INFLIGHT; i++) {
		k_sem_give(&inflight_sem);
	}
}

/* ---- Servicio GATT ---------------------------------------------------------------------------------------- */
static ssize_t on_write_cmd(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf, uint16_t len,
			    uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(flags);

	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}
	if (len < BANCO_CMD_HDR || len > BANCO_CMD_MAX) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}
	const uint8_t *b = buf;

	if (b[1] == BANCO_OP_KEEPALIVE) {
		banco_core_keepalive();   /* en el acto: no ocupa la cola */
		return len;
	}
	if (banco_core_post(b, (uint8_t)len) != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);   /* cola llena: el dashboard ve la orden sin respuesta */
	}
	return len;
}

BT_GATT_SERVICE_DEFINE(banco_svc,
	BT_GATT_PRIMARY_SERVICE(&uuid_svc),
	/* attrs[1..2]: CMD */
	BT_GATT_CHARACTERISTIC(&uuid_cmd.uuid, BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP,
			       BT_GATT_PERM_WRITE, NULL, on_write_cmd, NULL),
	/* attrs[3..5]: RESP */
	BT_GATT_CHARACTERISTIC(&uuid_resp.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	/* attrs[6..8]: STATUS */
	BT_GATT_CHARACTERISTIC(&uuid_status.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	/* attrs[9..11]: STREAM */
	BT_GATT_CHARACTERISTIC(&uuid_stream.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	/* attrs[12..14]: LOG */
	BT_GATT_CHARACTERISTIC(&uuid_log.uuid, BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
);

static const struct bt_gatt_attr *attr_for(uint8_t ch)
{
	switch (ch) {
	case BANCO_CH_RESP:   return &banco_svc.attrs[4];
	case BANCO_CH_STATUS: return &banco_svc.attrs[7];
	case BANCO_CH_STREAM: return &banco_svc.attrs[10];
	case BANCO_CH_LOG:    return &banco_svc.attrs[13];
	default:              return NULL;
	}
}

/* ---- Envío ------------------------------------------------------------------------------------------------ */
static void sent_cb(struct bt_conn *conn, void *user_data)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(user_data);
	k_sem_give(&inflight_sem);   /* satura en BANCO_BLE_INFLIGHT: un callback tardío no pasa del límite */
}

uint32_t banco_ble_free(void)
{
	return k_sem_count_get(&inflight_sem);
}

bool banco_ble_ready_for(uint8_t ch)
{
	const struct bt_gatt_attr *attr = attr_for(ch);
	struct bt_conn *c = conn_get();

	if (attr == NULL || c == NULL) {
		if (c != NULL) {
			bt_conn_unref(c);
		}
		return false;
	}
	const bool ok = bt_gatt_is_subscribed(c, attr, BT_GATT_CCC_NOTIFY) &&
			bt_gatt_get_mtu(c) >= BANCO_MIN_ATT_MTU && k_sem_count_get(&inflight_sem) > 0U;

	bt_conn_unref(c);
	return ok;
}

int banco_ble_send(uint8_t ch, const uint8_t *data, uint16_t len, k_timeout_t wait)
{
	const struct bt_gatt_attr *attr = attr_for(ch);

	if (attr == NULL) {
		return -EINVAL;
	}
	struct bt_conn *c = conn_get();

	if (c == NULL) {
		return -ENOTCONN;
	}
	int rc;

	if (!bt_gatt_is_subscribed(c, attr, BT_GATT_CCC_NOTIFY)) {
		rc = -ENOTCONN;
	} else if ((uint32_t)bt_gatt_get_mtu(c) < (uint32_t)len + 3U) {
		rc = -EMSGSIZE;
		atomic_inc(&dropped);
	} else if (k_sem_take(&inflight_sem, wait) != 0) {
		rc = -EAGAIN;
		atomic_inc(&dropped);
	} else {
		struct bt_gatt_notify_params params = {
			.attr = attr,
			.data = data,
			.len = len,
			.func = sent_cb,
		};

		rc = bt_gatt_notify_cb(c, &params);
		if (rc != 0) {
			k_sem_give(&inflight_sem);
			atomic_inc(&dropped);
		}
	}
	bt_conn_unref(c);
	return rc;
}

uint32_t banco_ble_dropped(void)
{
	return (uint32_t)atomic_get(&dropped);
}

bool banco_ble_connected(void)
{
	struct bt_conn *c = conn_get();

	if (c == NULL) {
		return false;
	}
	bt_conn_unref(c);
	return true;
}

uint16_t banco_ble_mtu(void)
{
	struct bt_conn *c = conn_get();

	if (c == NULL) {
		return 0U;
	}
	const uint16_t mtu = bt_gatt_get_mtu(c);

	bt_conn_unref(c);
	return mtu;
}

/* ---- Advertising y conexión ------------------------------------------------------------------------------- */
static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_NAME_COMPLETE, BANCO_DEVICE_NAME, sizeof(BANCO_DEVICE_NAME) - 1),
};

static const struct bt_data sd[] = {
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, UUID_VAL(BANCO_UUID_SVC)),
};

static void start_advertising(void)
{
	/* Siempre rápido: en el banco el consumo del advertising no importa y se reconecta antes. */
	const int rc = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));

	if (rc != 0 && rc != -EALREADY) {
		LOG_ERR("bt_le_adv_start falló (rc=%d)", rc);
	} else {
		LOG_INF("Anunciándose como '%s'", BANCO_DEVICE_NAME);
	}
}

static void mtu_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_exchange_params *params)
{
	ARG_UNUSED(params);
	if (err != 0U) {
		LOG_WRN("Intercambio de MTU falló (err %u)", err);
	} else {
		LOG_INF("MTU ATT = %u", bt_gatt_get_mtu(conn));
	}
}

static void on_connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0U) {
		LOG_WRN("Conexión fallida (err 0x%02x)", err);
		return;
	}
	struct bt_conn *ref = bt_conn_ref(conn);
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *old = cur_conn;

	cur_conn = ref;
	k_spin_unlock(&conn_lock, key);
	if (old != NULL) {
		bt_conn_unref(old);
	}
	inflight_reset();

	static struct bt_gatt_exchange_params mtu_params = { .func = mtu_cb };

	(void)bt_gatt_exchange_mtu(conn, &mtu_params);

	const int prc = bt_conn_le_param_update(conn, BT_LE_CONN_PARAM(BLE_CONN_INTERVAL_MIN_UNITS,
									 BLE_CONN_INTERVAL_MAX_UNITS,
									 BLE_CONN_LATENCY, BLE_CONN_TIMEOUT_UNITS));
	if (prc != 0 && prc != -EALREADY) {
		LOG_WRN("bt_conn_le_param_update falló (rc=%d)", prc);
	}
#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	const int drc = bt_conn_le_data_len_update(conn, BT_LE_DATA_LEN_PARAM_MAX);

	if (drc != 0 && drc != -EALREADY) {
		LOG_WRN("bt_conn_le_data_len_update falló (rc=%d)", drc);
	}
#endif
	LOG_INF("Nodo de banco conectado");
	banco_core_link(true);
}

static void on_disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	k_spinlock_key_t key = k_spin_lock(&conn_lock);
	struct bt_conn *old = cur_conn;

	cur_conn = NULL;
	k_spin_unlock(&conn_lock, key);
	if (old != NULL) {
		bt_conn_unref(old);
	}
	inflight_reset();
	LOG_WRN("Nodo de banco desconectado (motivo 0x%02x)", reason);
	banco_core_link(false);
}

/* Con BT_MAX_CONN = 1 el objeto de conexión sigue ocupado en disconnected(): el advertising se reanuda aquí. */
static void on_recycled(void)
{
	start_advertising();
}

BT_CONN_CB_DEFINE(banco_conn_cb) = {
	.connected = on_connected,
	.disconnected = on_disconnected,
	.recycled = on_recycled,
};

/* Dirección propia del banco: la estática de fábrica (FICR) con el byte 2 cambiado. Sigue siendo estática
 * aleatoria y estable en cada arranque, pero distinta de la de producción. */
static void set_identity(void)
{
	bt_addr_le_t addr = { .type = BT_ADDR_LE_RANDOM };
	const uint32_t a0 = NRF_FICR->DEVICEADDR[0];
	const uint32_t a1 = NRF_FICR->DEVICEADDR[1];

	addr.a.val[0] = (uint8_t)(a0 & 0xFFU);
	addr.a.val[1] = (uint8_t)((a0 >> 8) & 0xFFU);
	addr.a.val[2] = (uint8_t)(((a0 >> 16) & 0xFFU) ^ 0x5AU);
	addr.a.val[3] = (uint8_t)((a0 >> 24) & 0xFFU);
	addr.a.val[4] = (uint8_t)(a1 & 0xFFU);
	addr.a.val[5] = (uint8_t)((a1 >> 8) & 0xFFU);
	BT_ADDR_SET_STATIC(&addr.a);

	const int rc = bt_id_create(&addr, NULL);

	if (rc < 0) {
		LOG_WRN("No se pudo fijar la dirección del banco (rc=%d): se usa la de fábrica", rc);
	}
}

void banco_ble_init(void)
{
	set_identity();

	const int rc = bt_enable(NULL);

	if (rc != 0) {
		LOG_ERR("bt_enable falló (rc=%d)", rc);
		return;
	}
	start_advertising();
}
