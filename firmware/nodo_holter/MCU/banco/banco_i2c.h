#ifndef BANCO_I2C_H_
#define BANCO_I2C_H_

/* ============================================================================
 *  banco_i2c.h — Bus I2C del banco (i2c0, P0.06/P0.08, dominio VCC) a través del árbitro de producción
 *  (i2c_bus.c): escaneo, batería por el ADS1015/ADS1115 (0x48), RTC DS3231 (0x68), IMU LSM6DS3 (0x6A/0x6B) y
 *  OLED SSD1306 (0x3C, driver de Zephyr + CFB, igual que ui_oled.c).
 *
 *  Todas las funciones se llaman desde el hilo del núcleo y duran pocos ms (el OLED, unas decenas). Las que
 *  devuelven datos los agregan a `w` (la respuesta ya empezada) solo si terminan bien.
 * ============================================================================ */

#include <stdbool.h>
#include <stdint.h>
#include "banco_codec.h"

void banco_i2c_init(void);

/* VCC recién encendido: espera que los chips arranquen y reanuda el bus. */
int banco_i2c_vcc_on(void);
/* VCC por cortarse: el OLED y el IMU pierden su configuración. */
void banco_i2c_vcc_off(void);

int banco_i2c_scan(banco_wr_t *w);
int banco_i2c_batt(banco_wr_t *w);
int banco_i2c_rtc_read(banco_wr_t *w);
int banco_i2c_rtc_set(banco_wr_t *w, const uint8_t *a, uint8_t na);
int banco_i2c_imu(banco_wr_t *w);
int banco_i2c_oled(uint8_t modo, const char *txt, uint8_t len);
int banco_i2c_recover(void);
/* Diagnóstico eléctrico: muestrea SDA y SCL como GPIO y, según el modo, suelta o reconecta los pines del TWIM.
 * Bloquea ~200 ms (en tramos de 20 ms con pausas, para no frenar el BLE). */
int banco_i2c_lineas(banco_wr_t *w, uint8_t modo);

/* Hora del DS3231 como epoch "ingenuo" (la hora local como si fuera UTC), para la SD. 0 si no se pudo leer. */
uint32_t banco_i2c_rtc_unix(void);

void banco_i2c_status(banco_wr_t *w);

#endif /* BANCO_I2C_H_ */
