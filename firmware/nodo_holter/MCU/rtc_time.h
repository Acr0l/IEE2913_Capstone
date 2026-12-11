#ifndef RTC_TIME_H_
#define RTC_TIME_H_

#include <stdint.h>
#include <stdbool.h>
#include "rtc_datetime.h"

/* RTC externo DS3231 accedido SOLO por I2C (SDA/SCL, dirección RTC_I2C_ADDR),
 * sin INT/SQW y sin el driver RTC de Zephyr (que exige isw-gpios). Provee:
 *   - timestamp UNIX de 32 bits para EMB-1 (marca de tiempo de datos).
 *   - determinación de horario diurno/nocturno para el Hilo de
 *     Control NIBP (30 min de día, 60 min de noche).
 *
 * El DS3231 cuelga del dominio VCC y no lleva pila: en Reposo no tiene alimentación y pierde la hora.
 * Cada vez que se inicia el monitoreo session.c lo programa con la hora local del navegador
 * (rtc_time_program). Hasta la primera hora programada o leída, los timestamps son relativos al arranque;
 * después se extrapola desde la última conocida.
 *
 * El bus I2C lo comparte con el OLED (prioridad máxima) y con el ADC externo
 * de batería; el acceso lo arbitra i2c_bus.c. Una tarea periódica del árbitro
 * (RTC_RESYNC_PERIOD_MS, solo con el bus activo) relee el DS3231 y refresca una caché en RAM; TODAS las
 * funciones públicas de abajo, salvo rtc_time_program(), leen esa caché y son seguras desde cualquier
 * hilo (incluido el hilo de Análisis a 250 Hz): nunca tocan el bus. */

/* Requiere i2c_bus_init() previo. No toca el bus (sin VCC no responde): solo registra la tarea
 * periódica de resincronización en el árbitro, que corre con el bus activo. */
void rtc_time_init(void);

/* Segundos desde epoch, usados como timestamp de 4 bytes en las
 * tramas de la microSD y en el registro de alarmas (ALM-5). */
uint32_t rtc_time_now_unix(void);

/* true si la hora actual cae en horario diurno [07:00, 23:00). */
bool rtc_time_is_daytime(void);

/* Programa la hora local (la que se quiere ver en el reloj): valida el calendario
 * (RTC_YEAR_MIN..RTC_YEAR_MAX), actualiza la caché de inmediato, escribe el DS3231 y lo verifica
 * leyéndolo de vuelta (hasta RTC_PROGRAM_RETRIES intentos, limpia la bandera OSF).
 * BLOQUEA unos ms y usa el bus: llamar con el bus activo, desde un hilo (session.c), no desde el
 * contexto GATT. Devuelve 0 si quedó escrita y verificada; -EINVAL si la fecha/hora no es válida; otro
 * negativo si el chip no respondió o no coincide (la caché queda con la hora recibida, extrapolada con
 * el reloj del sistema, pero rtc_time_programmed() queda en false).
 * Si el chip no se dejó programar, NADA se detiene: la tarea periódica del árbitro I2C (cada
 * RTC_RESYNC_PERIOD_MS) vuelve a intentar la escritura y la verificación con la hora extrapolada hasta
 * lograrlo; en ese momento rtc_time_programmed() pasa a true y g_telemetry.time_programmed también (las
 * tramas dejan de llevar «hora inválida» y el planificador de presión pasa al calendario del RTC).
 * De la hora local sale el horario día/noche del NIBP (07:00-22:59 de día, resto de noche). */
int rtc_time_program(const rtc_datetime_t *dt);

/* true si rtc_time_program() terminó con éxito en la sesión en curso. */
bool rtc_time_programmed(void);

/* Llamado al detener el monitoreo: el DS3231 pierde la alimentación y con ella la hora. También cancela
 * el reintento de programación pendiente. */
void rtc_time_invalidate(void);

/* Hora actual (desde la caché; no toca el bus). */
void rtc_time_get(rtc_datetime_t *dt);

/* Estado del reloj (diagnóstico). */
#define RTC_STATUS_PROGRAMMED      0x01   /* hora programada y verificada en esta sesión */
#define RTC_STATUS_DS3231_OK       0x02   /* última lectura del DS3231 exitosa */
#define RTC_STATUS_OSF             0x04   /* OSF: el oscilador se detuvo, hora dudosa */
uint8_t rtc_time_status(void);

#endif /* RTC_TIME_H_ */
