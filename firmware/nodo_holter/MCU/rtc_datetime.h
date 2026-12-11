#ifndef RTC_DATETIME_H_
#define RTC_DATETIME_H_

#include <stdint.h>
#include <stdbool.h>

/* ============================================================================
 *  rtc_datetime.h — Fecha/hora "de pared" y conversiones puras (sin Zephyr).
 *
 *  Se separan de rtc_time.c para poder probarlas en el PC. Toda la aritmética es de calendario
 *  gregoriano proléptico (algoritmos days_from_civil / civil_from_days de
 *  H. Hinnant), sin zona horaria ni DST: el DS3231 guarda la hora LOCAL que
 *  muestra el reloj, y el "epoch" que se usa en el firmware es un epoch
 *  "ingenuo" (esa hora local convertida como si fuera UTC), coherente con rtc_time_is_daytime().
 * ============================================================================ */

typedef struct {
	uint16_t year;    /* 2000..2099 (el DS3231 solo guarda 2 dígitos + siglo) */
	uint8_t  month;   /* 1..12 */
	uint8_t  day;     /* 1..31 */
	uint8_t  hour;    /* 0..23 */
	uint8_t  minute;  /* 0..59 */
	uint8_t  second;  /* 0..59 */
} rtc_datetime_t;

/* Rango de años aceptado al programar la hora (descarta basura obvia: un
 * nodo sin hora real suele mandar 1970 o 2000). */
#define RTC_YEAR_MIN  2024
#define RTC_YEAR_MAX  2099

static inline bool rtc_is_leap(uint16_t y)
{
	return ((y % 4U) == 0U && (y % 100U) != 0U) || ((y % 400U) == 0U);
}

static inline uint8_t rtc_days_in_month(uint16_t y, uint8_t m)
{
	static const uint8_t dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	if (m == 2U && rtc_is_leap(y)) {
		return 29U;
	}
	return dm[m - 1U];
}

static inline bool rtc_datetime_valid(const rtc_datetime_t *dt)
{
	if (dt->year < RTC_YEAR_MIN || dt->year > RTC_YEAR_MAX) {
		return false;
	}
	if (dt->month < 1U || dt->month > 12U) {
		return false;
	}
	if (dt->day < 1U || dt->day > rtc_days_in_month(dt->year, dt->month)) {
		return false;
	}
	return dt->hour < 24U && dt->minute < 60U && dt->second < 60U;
}

/* Días desde 1970-01-01 (válido para año >= 1970). */
static inline uint32_t rtc_days_from_civil(uint16_t y, uint8_t m, uint8_t d)
{
	int32_t yy = (int32_t)y - (m <= 2U ? 1 : 0);
	int32_t era = yy / 400;                                   /* yy > 0 */
	uint32_t yoe = (uint32_t)(yy - era * 400);                /* [0, 399] */
	uint32_t mp = (uint32_t)((m + 9U) % 12U);                 /* mar = 0 ... feb = 11 */
	uint32_t doy = (153U * mp + 2U) / 5U + d - 1U;            /* [0, 365] */
	uint32_t doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;  /* [0, 146096] */

	return (uint32_t)(era * 146097 + (int32_t)doe - 719468);
}

static inline uint32_t rtc_datetime_to_epoch(const rtc_datetime_t *dt)
{
	return rtc_days_from_civil(dt->year, dt->month, dt->day) * 86400U +
	       (uint32_t)dt->hour * 3600U + (uint32_t)dt->minute * 60U + dt->second;
}

static inline void rtc_epoch_to_datetime(uint32_t epoch, rtc_datetime_t *dt)
{
	uint32_t days = epoch / 86400U;
	uint32_t rem = epoch % 86400U;
	int32_t z = (int32_t)days + 719468;
	int32_t era = z / 146097;                                  /* z > 0 */
	uint32_t doe = (uint32_t)(z - era * 146097);               /* [0, 146096] */
	uint32_t yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
	int32_t y = (int32_t)yoe + era * 400;
	uint32_t doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
	uint32_t mp = (5U * doy + 2U) / 153U;
	uint32_t d = doy - (153U * mp + 2U) / 5U + 1U;
	uint32_t m = (mp < 10U) ? (mp + 3U) : (mp - 9U);

	if (m <= 2U) {
		y++;
	}
	dt->year = (uint16_t)y;
	dt->month = (uint8_t)m;
	dt->day = (uint8_t)d;
	dt->hour = (uint8_t)(rem / 3600U);
	dt->minute = (uint8_t)((rem % 3600U) / 60U);
	dt->second = (uint8_t)(rem % 60U);
}

/* Día de la semana en la convención del DS3231 (1..7, aquí lunes = 1).
 * El chip solo exige que sea consistente e incremente a medianoche. */
static inline uint8_t rtc_day_of_week(uint32_t epoch)
{
	/* 1970-01-01 fue jueves (= 4 con lunes = 1). */
	return (uint8_t)(((epoch / 86400U) + 3U) % 7U + 1U);
}

static inline uint8_t rtc_bin2bcd(uint8_t v)
{
	return (uint8_t)(((v / 10U) << 4) | (v % 10U));
}

#endif /* RTC_DATETIME_H_ */
