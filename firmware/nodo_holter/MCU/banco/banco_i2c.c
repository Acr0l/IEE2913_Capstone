#include "banco_i2c.h"
#include "banco_param.h"
#include "i2c_bus.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/i2c.h>
#include <hal/nrf_gpio.h>
#include <zephyr/display/cfb.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

LOG_MODULE_REGISTER(banco_i2c, LOG_LEVEL_INF);

#define ADDR_OLED   0x3C
#define ADDR_IMU_A  0x6A
#define ADDR_IMU_B  0x6B

#define ADS_REG_CONV   0x00
#define ADS_REG_CFG    0x01
#define ADS_CFG_START  BATTERY_ADS_CONFIG   /* single-shot, AIN0-GND, ±4,096 V, comparador off */
#define ADS_LSB_V      (4.096f / 32768.0f)  /* ADS1115; el ADS1015 entrega 12 bit alineados a la izquierda: igual */

#define DS_REG_SEC     0x00
#define DS_REG_CTRL    0x0E
#define DS_REG_STATUS  0x0F
#define DS_OSF         0x80

#define LSM_WHO_AM_I   0x0F
#define LSM_CTRL1_XL   0x10
#define LSM_CTRL2_G    0x11
#define LSM_CTRL3_C    0x12
#define LSM_OUT_TEMP_L 0x20
#define LSM_ODR_104_2G 0x40   /* 104 Hz, ±2 g */
#define LSM_ODR_104_250DPS 0x40
#define LSM_BDU_IFINC  0x44   /* actualización por bloque + autoincremento de dirección */

#define OLED_LOCK_MS   500

static const struct device *const i2c_dev = DEVICE_DT_GET(DT_NODELABEL(i2c0));
static const struct device *const oled = DEVICE_DT_GET(DT_ALIAS(oled0));

static uint8_t found;          /* BANCO_I2C_* del último escaneo */
static uint8_t imu_addr;
static bool    imu_cfg;
static bool    oled_up;        /* inicializado desde el último encendido de VCC */
static bool    oled_on;
static bool    cfb_ready;
static bool    last_err;
static bool    last_osf;

static int note(int rc, const char *what)
{
	last_err = (rc != 0);
	if (rc != 0) {
		LOG_WRN("%s: rc=%d%s", what, rc, rc == -ESHUTDOWN ? " (bus suspendido: ¿VCC apagado?)" : "");
	}
	return rc;
}

void banco_i2c_init(void)
{
	found = 0U;
	imu_addr = 0U;
}

static bool lineas_sueltas;   /* pines I2C soltados con BANCO_OP_I2C_LINEAS */

int banco_i2c_vcc_on(void)
{
	/* El DS3231, el OLED y el ADS arrancan en unos ms; el bus se reanuda con los pull-up ya alimentados. */
	k_msleep(20);
	const int rc = i2c_bus_resume();

	if (rc != 0 && rc != -EALREADY) {
		LOG_WRN("No se pudo reanudar el bus I2C (rc=%d)", rc);
		return rc;
	}
	lineas_sueltas = false;
	LOG_INF("Bus I2C activo");
	return 0;
}

void banco_i2c_vcc_off(void)
{
	oled_up = false;
	oled_on = false;
	imu_cfg = false;
}

/* ---- Escaneo -------------------------------------------------------------------------------------------- */
static uint8_t bit_of_addr(uint8_t a)
{
	switch (a) {
	case ADDR_OLED:             return BANCO_I2C_OLED;
	case BATTERY_ADC_I2C_ADDR:  return BANCO_I2C_ADS;
	case RTC_I2C_ADDR:          return BANCO_I2C_RTC;
	case ADDR_IMU_A:
	case ADDR_IMU_B:            return BANCO_I2C_IMU;
	default:                    return 0U;
	}
}

int banco_i2c_scan(banco_wr_t *w)
{
	uint8_t list[32];
	uint8_t n = 0U;
	uint8_t bits = 0U;
	const uint8_t zero = 0x00;   /* un byte inocuo: puntero de registro 0 / byte de control del SSD1306 */

	if (!i2c_bus_is_powered()) {
		return note(-ESHUTDOWN, "Escaneo I2C");
	}
	for (uint8_t a = 0x08; a <= 0x77; a++) {
		if (i2c_bus_write(a, &zero, 1) == 0) {
			if (n < sizeof(list)) {
				list[n++] = a;
			}
			bits |= bit_of_addr(a);
			if (a == ADDR_IMU_A || a == ADDR_IMU_B) {
				imu_addr = a;
			}
		}
	}
	found = bits;
	last_err = false;
	banco_put_u8(w, n);
	banco_put_bytes(w, list, n);

	char txt[3 * sizeof(list) + 1];
	size_t o = 0;

	txt[0] = '\0';
	for (uint8_t i = 0; i < n && o + 4 < sizeof(txt); i++) {
		o += (size_t)snprintf(&txt[o], sizeof(txt) - o, " %02X", list[i]);
	}
	LOG_INF("Escaneo I2C: %u dispositivo(s):%s", n, n ? txt : " ninguno");
	return 0;
}

/* ---- Batería (ADS1015 / ADS1115) ------------------------------------------------------------------------------ */
int banco_i2c_batt(banco_wr_t *w)
{
	const uint8_t cfg[3] = { ADS_REG_CFG, (uint8_t)(ADS_CFG_START >> 8), (uint8_t)(ADS_CFG_START & 0xFF) };
	uint8_t b[2];
	int rc = i2c_bus_write(BATTERY_ADC_I2C_ADDR, cfg, sizeof(cfg));

	if (rc != 0) {
		return note(rc, "ADS: no responde en 0x48");
	}
	k_msleep(BATTERY_ADS_FIRST_WAIT_MS);
	uint16_t rd_cfg = 0;

	for (int i = 0; i < BATTERY_ADS_POLL_MAX; i++) {
		rc = i2c_bus_burst_read(BATTERY_ADC_I2C_ADDR, ADS_REG_CFG, b, 2);
		if (rc != 0) {
			return note(rc, "ADS: lectura de configuración");
		}
		rd_cfg = (uint16_t)((b[0] << 8) | b[1]);
		if (rd_cfg & 0x8000U) {
			break;   /* OS = 1: conversión terminada */
		}
		k_msleep(BATTERY_ADS_POLL_MS);
	}
	if (!(rd_cfg & 0x8000U)) {
		return note(-ETIMEDOUT, "ADS: la conversión no terminó");
	}
	rc = i2c_bus_burst_read(BATTERY_ADC_I2C_ADDR, ADS_REG_CONV, b, 2);
	if (rc != 0) {
		return note(rc, "ADS: lectura de la conversión");
	}
	const int16_t raw = (int16_t)((b[0] << 8) | b[1]);
	const float v_pin = (float)raw * ADS_LSB_V;
	const float v_pack = v_pin * banco_param_get(BANCO_P_BATT_RELACION);

	last_err = false;
	banco_put_u16(w, (uint16_t)raw);
	banco_put_u16(w, rd_cfg);
	banco_put_f32(w, v_pin);
	banco_put_f32(w, v_pack);
	LOG_INF("Batería: crudo %d, %.3f V en el pin, pack %.3f V", raw, (double)v_pin, (double)v_pack);
	return 0;
}

/* ---- RTC DS3231 ------------------------------------------------------------------------------------------------- */
static int rtc_get(banco_rtc_t *r)
{
	uint8_t b[0x13];
	const int rc = i2c_bus_burst_read(RTC_I2C_ADDR, DS_REG_SEC, b, sizeof(b));

	if (rc != 0) {
		return rc;
	}
	r->seg = banco_bcd2bin(b[0] & 0x7F);
	r->min = banco_bcd2bin(b[1] & 0x7F);
	if (b[2] & 0x40) {   /* formato 12 h */
		uint8_t h = banco_bcd2bin(b[2] & 0x1F);

		if (h == 12U) {
			h = 0U;
		}
		r->hora = (uint8_t)(h + ((b[2] & 0x20) ? 12U : 0U));
	} else {
		r->hora = banco_bcd2bin(b[2] & 0x3F);
	}
	r->dia_sem = b[3] & 0x07;
	r->dia = banco_bcd2bin(b[4] & 0x3F);
	r->mes = banco_bcd2bin(b[5] & 0x1F);
	r->anio = (uint16_t)(2000U + banco_bcd2bin(b[6]) + ((b[5] & 0x80) ? 100U : 0U));
	r->control = b[DS_REG_CTRL];
	r->status = b[DS_REG_STATUS];
	r->osf = (b[DS_REG_STATUS] & DS_OSF) ? 1U : 0U;
	r->temp_x100 = (int16_t)((int8_t)b[0x11] * 100 + ((b[0x12] >> 6) & 0x03) * 25);
	last_osf = r->osf != 0U;
	return 0;
}

int banco_i2c_rtc_read(banco_wr_t *w)
{
	banco_rtc_t r;
	const int rc = rtc_get(&r);

	if (rc != 0) {
		return note(rc, "RTC: no responde en 0x68");
	}
	last_err = false;
	banco_enc_rtc(w, &r);
	LOG_INF("RTC: %04u-%02u-%02u %02u:%02u:%02u%s, %d,%02d °C", r.anio, r.mes, r.dia, r.hora, r.min, r.seg,
		r.osf ? " (OSF: hora no confiable)" : "", r.temp_x100 / 100, (r.temp_x100 < 0 ? -r.temp_x100 : r.temp_x100) % 100);
	return 0;
}

int banco_i2c_rtc_set(banco_wr_t *w, const uint8_t *a, uint8_t na)
{
	if (na < 8U) {
		return -EINVAL;
	}
	const uint16_t anio = banco_get_u16(a);
	const uint8_t mes = a[2], dia = a[3], hora = a[4], min = a[5], seg = a[6], dsem = a[7];

	if (anio < 2000U || anio > 2199U || mes < 1U || mes > 12U || dia < 1U || dia > 31U || hora > 23U ||
	    min > 59U || seg > 59U || dsem < 1U || dsem > 7U) {
		return -EINVAL;
	}
	const uint8_t wr[8] = {
		DS_REG_SEC, banco_bin2bcd(seg), banco_bin2bcd(min), banco_bin2bcd(hora), dsem, banco_bin2bcd(dia),
		(uint8_t)(banco_bin2bcd(mes) | ((anio >= 2100U) ? 0x80 : 0x00)), banco_bin2bcd((uint8_t)(anio % 100U)),
	};
	int rc = i2c_bus_write(RTC_I2C_ADDR, wr, sizeof(wr));

	if (rc != 0) {
		return note(rc, "RTC: escritura de la hora");
	}
	uint8_t st;

	rc = i2c_bus_burst_read(RTC_I2C_ADDR, DS_REG_STATUS, &st, 1);
	if (rc == 0) {
		const uint8_t clr[2] = { DS_REG_STATUS, (uint8_t)(st & ~DS_OSF) };

		rc = i2c_bus_write(RTC_I2C_ADDR, clr, sizeof(clr));
	}
	if (rc != 0) {
		return note(rc, "RTC: borrado de OSF");
	}
	LOG_INF("RTC programado: %04u-%02u-%02u %02u:%02u:%02u", anio, mes, dia, hora, min, seg);
	return banco_i2c_rtc_read(w);
}

/* Días desde 1970-01-01 (calendario civil). */
static int32_t days_from_civil(int32_t y, uint32_t m, uint32_t d)
{
	y -= (m <= 2U) ? 1 : 0;
	const int32_t era = (y >= 0 ? y : y - 399) / 400;
	const uint32_t yoe = (uint32_t)(y - era * 400);
	const uint32_t doy = (153U * (m + (m > 2U ? (uint32_t)-3 : 9U)) + 2U) / 5U + d - 1U;
	const uint32_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;

	return era * 146097 + (int32_t)doe - 719468;
}

uint32_t banco_i2c_rtc_unix(void)
{
	banco_rtc_t r;

	if (!i2c_bus_is_powered() || rtc_get(&r) != 0 || r.mes < 1U || r.mes > 12U || r.dia < 1U) {
		return 0U;
	}
	const int32_t days = days_from_civil(r.anio, r.mes, r.dia);

	return (uint32_t)days * 86400U + r.hora * 3600U + r.min * 60U + r.seg;
}

/* ---- IMU LSM6DS3 ------------------------------------------------------------------------------------------------ */
static int imu_probe(uint8_t *who)
{
	const uint8_t cand[2] = { imu_addr ? imu_addr : ADDR_IMU_A, imu_addr == ADDR_IMU_B ? ADDR_IMU_A : ADDR_IMU_B };

	for (int i = 0; i < 2; i++) {
		if (i2c_bus_burst_read(cand[i], LSM_WHO_AM_I, who, 1) == 0) {
			if (imu_addr != cand[i]) {
				imu_cfg = false;
			}
			imu_addr = cand[i];
			return 0;
		}
	}
	return -ENODEV;
}

int banco_i2c_imu(banco_wr_t *w)
{
	uint8_t who = 0;
	int rc = imu_probe(&who);

	if (rc != 0) {
		return note(rc, "IMU: no responde en 0x6A ni 0x6B");
	}
	if (!imu_cfg) {
		const uint8_t c3[2] = { LSM_CTRL3_C, LSM_BDU_IFINC };
		const uint8_t c1[2] = { LSM_CTRL1_XL, LSM_ODR_104_2G };
		const uint8_t c2[2] = { LSM_CTRL2_G, LSM_ODR_104_250DPS };

		rc = i2c_bus_write(imu_addr, c3, 2);
		if (rc == 0) {
			rc = i2c_bus_write(imu_addr, c1, 2);
		}
		if (rc == 0) {
			rc = i2c_bus_write(imu_addr, c2, 2);
		}
		if (rc != 0) {
			return note(rc, "IMU: configuración");
		}
		imu_cfg = true;
		k_msleep(80);   /* primera muestra válida del giróscopo tras encenderlo */
	}
	uint8_t b[14];

	rc = i2c_bus_burst_read(imu_addr, LSM_OUT_TEMP_L, b, sizeof(b));
	if (rc != 0) {
		return note(rc, "IMU: lectura");
	}
	const int16_t t = (int16_t)(b[0] | (b[1] << 8));
	int16_t g[3], x[3];

	for (int i = 0; i < 3; i++) {
		g[i] = (int16_t)(b[2 + 2 * i] | (b[3 + 2 * i] << 8));
		x[i] = (int16_t)(b[8 + 2 * i] | (b[9 + 2 * i] << 8));
	}
	last_err = false;
	banco_put_u8(w, imu_addr);
	banco_put_u8(w, who);
	for (int i = 0; i < 3; i++) {
		banco_put_u16(w, (uint16_t)x[i]);
	}
	for (int i = 0; i < 3; i++) {
		banco_put_u16(w, (uint16_t)g[i]);
	}
	banco_put_u16(w, (uint16_t)t);
	LOG_INF("IMU 0x%02X: WHO_AM_I 0x%02X, acel %d %d %d, giro %d %d %d", imu_addr, who, x[0], x[1], x[2], g[0], g[1],
		g[2]);
	return 0;
}

/* ---- OLED SSD1306 --------------------------------------------------------------------------------------------------
 * Igual que ui_oled.c: tras dar VCC se vuelve a correr la init del driver (el chip perdió su configuración). Solo
 * cfb_framebuffer_finalize() y display_blanking_*() generan tráfico I2C: se envuelven con el lock del OLED. */
static int oled_bus(int (*fn)(const struct device *))
{
	int rc = i2c_bus_oled_lock(K_MSEC(OLED_LOCK_MS));

	if (rc == 0) {
		rc = fn(oled);
		i2c_bus_oled_unlock();
	}
	return rc;
}

static int oled_up_now(void)
{
	if (oled_up) {
		return 0;
	}
	if (!i2c_bus_is_powered()) {
		return -ESHUTDOWN;
	}
	if (oled->ops.init == NULL) {
		return -ENOTSUP;
	}
	int rc = oled_bus(oled->ops.init);

	if (rc != 0) {
		return rc;
	}
	if (!cfb_ready) {
		rc = cfb_framebuffer_init(oled);
		if (rc != 0) {
			return rc;
		}
		(void)cfb_framebuffer_set_font(oled, 0);
		cfb_ready = true;
	}
	oled_up = true;
	return 0;
}

static void oled_lines(const char *const *lines, unsigned n)
{
	uint8_t fw = 8, fh = 16;
	const uint16_t h = (uint16_t)cfb_get_display_parameter(oled, CFB_DISPLAY_HEIGHT);

	(void)cfb_get_font_size(oled, 0, &fw, &fh);
	for (unsigned i = 0; i < n && (i + 1U) * fh <= h; i++) {
		(void)cfb_print(oled, lines[i], 0, (int16_t)(i * fh));
	}
}

int banco_i2c_oled(uint8_t modo, const char *txt, uint8_t len)
{
	if (modo > BANCO_OLED_TEXTO) {
		return -EINVAL;
	}
	if (modo == BANCO_OLED_OFF) {
		if (!oled_up) {
			oled_on = false;
			return 0;
		}
		const int rc = oled_bus(display_blanking_on);

		if (rc == 0) {
			oled_on = false;
			LOG_INF("OLED apagado");
		}
		return note(rc, "OLED: apagar");
	}
	int rc = oled_up_now();

	if (rc != 0) {
		return note(rc, "OLED: inicialización (0x3C)");
	}
	cfb_framebuffer_clear(oled, false);
	if (modo == BANCO_OLED_PRUEBA) {
		char l3[24];

		snprintf(l3, sizeof(l3), "t=%u s", (unsigned)(k_uptime_get_32() / 1000U));
		const char *const lines[] = { "HOLTER BANCO", "OLED OK 128x64", l3, "0123456789ABCDEF" };

		oled_lines(lines, ARRAY_SIZE(lines));
	} else if (modo == BANCO_OLED_LLENO) {
		(void)cfb_framebuffer_invert(oled);
	} else {
		/* Texto: ASCII imprimible, '|' separa líneas. */
		static char buf[64];
		const char *lines[4];
		unsigned n = 0;
		size_t k = 0;

		lines[n++] = buf;
		for (uint8_t i = 0; i < len && k < sizeof(buf) - 1U; i++) {
			const char c = txt[i];

			if (c == '\0') {
				break;
			}
			if (c == '|') {
				buf[k++] = '\0';
				if (n < ARRAY_SIZE(lines)) {
					lines[n++] = &buf[k];
				}
				continue;
			}
			buf[k++] = (c >= 0x20 && c < 0x7F) ? c : '?';
		}
		buf[k] = '\0';
		oled_lines(lines, n);
	}
	rc = oled_bus(cfb_framebuffer_finalize);
	if (rc == 0) {
		rc = oled_bus(display_blanking_off);
	}
	if (rc == 0) {
		oled_on = true;
		LOG_INF("OLED: %s", modo == BANCO_OLED_PRUEBA ? "pantalla de prueba" :
				    modo == BANCO_OLED_LLENO ? "todos los píxeles" : "texto");
	}
	return note(rc, "OLED: dibujo");
}

int banco_i2c_recover(void)
{
	if (!i2c_bus_is_powered()) {
		return note(-ESHUTDOWN, "Recuperación del bus");
	}
	int rc = i2c_bus_oled_lock(K_MSEC(OLED_LOCK_MS));

	if (rc == 0) {
		rc = i2c_recover_bus(i2c_dev);
		i2c_bus_oled_unlock();
	}
	if (rc == 0) {
		LOG_INF("Bus I2C: recuperación hecha");
	}
	return note(rc, "Recuperación del bus");
}

/* ---- Líneas SDA / SCL como GPIO ---------------------------------------------------------------------------- */
#define PIN_SDA  NRF_GPIO_PIN_MAP(0, 6)
#define PIN_SCL  NRF_GPIO_PIN_MAP(0, 8)
#define LIN_TRAMOS     10
#define LIN_TRAMO_US   20000U

int banco_i2c_lineas(banco_wr_t *w, uint8_t modo)
{
	if (modo > BANCO_LIN_RECONECTAR) {
		return -EINVAL;
	}
	if (modo == BANCO_LIN_SOLTAR && i2c_bus_is_powered()) {
		(void)i2c_bus_suspend();
	}
	if (modo == BANCO_LIN_RECONECTAR) {
		const int rc = i2c_bus_resume();

		if (rc != 0 && rc != -EALREADY) {
			return note(rc, "Reconectar el TWIM");
		}
		lineas_sueltas = false;
		LOG_INF("Pines I2C devueltos al TWIM");
	}
	if (!i2c_bus_is_powered()) {
		/* Pines sueltos (o VCC apagado): entrada sin pull, con el buffer conectado para poder leerlos. */
		nrf_gpio_cfg_input(PIN_SDA, NRF_GPIO_PIN_NOPULL);
		nrf_gpio_cfg_input(PIN_SCL, NRF_GPIO_PIN_NOPULL);
		if (modo == BANCO_LIN_SOLTAR && !lineas_sueltas) {
			lineas_sueltas = true;
			LOG_INF("Pines I2C sueltos: el nRF ya no toca SDA ni SCL (escaneo y lecturas quedan sin bus)");
		}
	}

	uint32_t n = 0, sda_hi = 0, scl_hi = 0, sda_ch = 0, scl_ch = 0;
	uint32_t prev = nrf_gpio_port_in_read(NRF_P0);
	const int64_t t0 = k_uptime_get();

	for (int t = 0; t < LIN_TRAMOS; t++) {
		const uint32_t c0 = k_cycle_get_32();
		const uint32_t dur = k_us_to_cyc_ceil32(LIN_TRAMO_US);

		while ((k_cycle_get_32() - c0) < dur) {
			const uint32_t in = nrf_gpio_port_in_read(NRF_P0);
			const uint32_t x = in ^ prev;

			sda_hi += (in >> 6) & 1U;
			scl_hi += (in >> 8) & 1U;
			sda_ch += (x >> 6) & 1U;
			scl_ch += (x >> 8) & 1U;
			prev = in;
			n++;
		}
		k_msleep(2);   /* deja correr el BLE y el resto de los hilos */
	}

	const banco_lineas_t r = {
		.modo = modo,
		.conectado = i2c_bus_is_powered() ? 1U : 0U,
		.sda_alto_pm = (uint16_t)((sda_hi * 1000ULL) / MAX(n, 1U)),
		.scl_alto_pm = (uint16_t)((scl_hi * 1000ULL) / MAX(n, 1U)),
		.sda_cambios = (uint16_t)MIN(sda_ch, 65535U),
		.scl_cambios = (uint16_t)MIN(scl_ch, 65535U),
		.muestras = n,
		.ms = (uint16_t)(k_uptime_get() - t0),
	};

	LOG_INF("Líneas I2C (%s): SDA %u.%u %% alto, %u cambios; SCL %u.%u %% alto, %u cambios",
		r.conectado ? "TWIM" : "sueltas", r.sda_alto_pm / 10U, r.sda_alto_pm % 10U, r.sda_cambios,
		r.scl_alto_pm / 10U, r.scl_alto_pm % 10U, r.scl_cambios);
	banco_enc_lineas(w, &r);
	return 0;
}

void banco_i2c_status(banco_wr_t *w)
{
	banco_i2c_t s = {
		.bus = i2c_bus_is_powered() ? 1U : 0U,
		.encontrados = found,
		.oled = oled_on ? 1U : 0U,
		.imu_dir = imu_addr,
	};

	if (last_err) {
		s.ind |= BANCO_IND_I2C_ERR;
	}
	if (last_osf) {
		s.ind |= BANCO_IND_I2C_OSF;
	}
	s.estado = s.bus ? BANCO_EST_ENCENDIDA : BANCO_EST_APAGADA;
	banco_enc_i2c(w, &s);
}
