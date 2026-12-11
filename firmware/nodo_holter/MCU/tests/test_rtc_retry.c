/* Reloj (rtc_time.c REAL) con un DS3231 simulado que no responde: el inicio no se detiene, la hora sigue saliendo
 * de la recibida (extrapolada), y la tarea periódica reintenta la programación hasta lograrla.
 *   make -C tests rtc */
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include "app_config.h"
#include "rtc_datetime.h"
#include "telemetry.h"

int stub_log_enabled;
int64_t stub_now_ms = 5000;
telemetry_t g_telemetry;
struct k_mutex g_telemetry_mutex;

/* ---- DS3231 simulado ---- */
static bool chip_alive;
static bool chip_garbles;      /* responde, pero lo leído no coincide con lo escrito */
static uint32_t chip_epoch = 946684800U;   /* 2000-01-01: sin pila arranca en cualquier fecha */
static int64_t chip_set_at;
static uint8_t chip_status = 0x80;         /* OSF activa tras perder la alimentación */
static int chip_time_writes;
static int (*sync_task)(void *);

static uint8_t bcd2bin(uint8_t v) { return (uint8_t)((v >> 4) * 10 + (v & 0x0F)); }
int i2c_bus_write(uint16_t addr, const uint8_t *b, size_t n)
{
	(void)addr;
	if (!chip_alive) { return -EIO; }
	if (n == 8 && b[0] == 0x00) {
		const rtc_datetime_t dt = { .year = (uint16_t)(2000 + bcd2bin(b[7])), .month = bcd2bin(b[6] & 0x1F),
					    .day = bcd2bin(b[5]), .hour = bcd2bin(b[3] & 0x3F), .minute = bcd2bin(b[2]),
					    .second = bcd2bin(b[1] & 0x7F) };

		chip_epoch = rtc_datetime_to_epoch(&dt) + (chip_garbles ? 3600U : 0U);
		chip_set_at = stub_now_ms;
		chip_time_writes++;
	} else if (n == 2 && b[0] == 0x0F) {
		chip_status = b[1];
	}
	return 0;
}
int i2c_bus_burst_read(uint16_t addr, uint8_t reg, uint8_t *b, size_t n)
{
	(void)addr;
	if (!chip_alive) { return -EIO; }
	if (reg == 0x0F && n == 1) { b[0] = chip_status; return 0; }

	rtc_datetime_t dt;

	rtc_epoch_to_datetime(chip_epoch + (uint32_t)((stub_now_ms - chip_set_at) / 1000), &dt);
	memset(b, 0, n);
	b[0] = rtc_bin2bcd(dt.second); b[1] = rtc_bin2bcd(dt.minute); b[2] = rtc_bin2bcd(dt.hour);
	b[4] = rtc_bin2bcd(dt.day); b[5] = rtc_bin2bcd(dt.month); b[6] = rtc_bin2bcd((uint8_t)(dt.year - 2000));
	if (n > 15) { b[15] = chip_status; }
	return 0;
}
int i2c_bus_register_task(const char *n, uint32_t p, uint32_t f, int (*fn)(void *), void *c)
{ (void)n; (void)p; (void)f; (void)c; sync_task = fn; return 0; }

#include "../rtc_time.c"

static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { g_fail++; printf("  FALLA: " __VA_ARGS__); printf("\n"); } \
			   else { printf("  ok: " __VA_ARGS__); printf("\n"); } } while (0)

static void tick_10s(void) { stub_now_ms += RTC_RESYNC_PERIOD_MS; (void)sync_task(NULL); }

int main(void)
{
	const rtc_datetime_t t = { .year = 2026, .month = 12, .day = 10, .hour = 10, .minute = 30, .second = 0 };
	const uint32_t t_epoch = rtc_datetime_to_epoch(&t);

	rtc_time_init();

	printf("inicio con el DS3231 sin responder\n");
	chip_alive = false;
	CHECK(rtc_time_program(&t) != 0, "rtc_time_program() informa el fallo (y vuelve: no se queda esperando)");
	CHECK(!rtc_time_programmed(), "hora NO programada: las tramas van con «hora inválida»");
	stub_now_ms += 7000;
	CHECK(rtc_time_now_unix() >= t_epoch + 7 && rtc_time_now_unix() <= t_epoch + 8,
	      "la hora sigue saliendo de la recibida, extrapolada (+%u s)", (unsigned)(rtc_time_now_unix() - t_epoch));

	printf("la tarea periódica reintenta mientras la sesión sigue\n");
	for (int i = 0; i < 6; i++) { tick_10s(); }
	CHECK(!rtc_time_programmed() && !g_telemetry.time_programmed && chip_time_writes == 0, "1 min sin chip: sigue pendiente");
	chip_alive = true;
	chip_garbles = true;
	tick_10s();
	CHECK(!rtc_time_programmed() && chip_time_writes == 1, "el chip responde pero no coincide lo leído: sigue pendiente");
	chip_garbles = false;
	tick_10s();
	CHECK(rtc_time_programmed() && g_telemetry.time_programmed, "en el reintento siguiente queda programada (y la telemetría lo sabe)");
	{
		const int64_t d = (int64_t)(chip_epoch + (uint32_t)((stub_now_ms - chip_set_at) / 1000)) - (int64_t)rtc_time_now_unix();

		CHECK(d >= -1 && d <= 1, "el chip quedó con la hora correcta (%u s después del inicio, dif %d s)",
		      (unsigned)(rtc_time_now_unix() - t_epoch), (int)d);
	}
	CHECK((chip_status & 0x80) == 0, "bandera OSF limpiada");
	{
		const int w = chip_time_writes;

		for (int i = 0; i < 5; i++) { tick_10s(); }
		CHECK(chip_time_writes == w, "ya programada: no se vuelve a escribir");
	}

	printf("fin de la sesión con la programación pendiente\n");
	chip_alive = false;
	(void)rtc_time_program(&t);
	rtc_time_invalidate();
	chip_alive = true;
	{
		const int w = chip_time_writes;

		for (int i = 0; i < 3; i++) { tick_10s(); }
		CHECK(chip_time_writes == w && !rtc_time_programmed(), "en Reposo no queda ningún reintento vivo");
	}

	printf("inicio normal\n");
	g_telemetry.time_programmed = false;
	{
		const int w = chip_time_writes;

		CHECK(rtc_time_program(&t) == 0 && rtc_time_programmed() && chip_time_writes == w + 1, "programada al primer intento");
		tick_10s();
		CHECK(chip_time_writes == w + 1, "sin reintentos de más");
	}

	printf("%s\n", g_fail ? "test_rtc_retry: FALLA" : "test_rtc_retry: OK");
	return g_fail ? 1 : 0;
}
