/* ============================================================================
 *  banco_main.c — Firmware de BANCO del Holter IEE2913 (CONFIG_HOLTER_BANCO=y, fragmento banco.conf).
 *
 *  Herramienta de pruebas de hardware por etapas, NO de monitoreo: no hay sesión, alarmas, planificador de
 *  presión ni Apagado Seguro. Cada dominio de alimentación y cada etapa se enciende y se prueba por separado
 *  desde el dashboard del Nodo de banco (Nodo, env "banco"). Una falla detectada es un indicador: nada se
 *  apaga ni se bloquea solo, salvo lo que se configure (política ante la pérdida del enlace, PARO local).
 *
 *  Reutiliza de producción la capa de hardware que no depende de la sesión (vcc.c, i2c_bus.c, unused_pins.c y,
 *  en las fases siguientes, saadc_stream.c, rtc_time.c, filters.c, sd_format.c, nibp_algo.c, nibp_health.c).
 *  Los pines salen del mismo holter_common.dtsi y las constantes del mismo app_config.h.
 *
 *  Orden de arranque: primero lo que da energía (todo en bajo), después buses, parámetros, interfaz, núcleo
 *  y BLE.
 * ============================================================================ */

#include "banco_act.h"
#include "banco_alim.h"
#include "banco_ble.h"
#include "banco_core.h"
#include "banco_i2c.h"
#include "banco_io.h"
#include "banco_param.h"
#include "banco_sd.h"
#include "banco_sen.h"
#include "banco_ecg.h"
#include "banco_ui.h"
#include "i2c_bus.h"
#include "unused_pins.h"
#include "vcc.h"
#include "app_config.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(banco_main, LOG_LEVEL_INF);

int main(void)
{
	/* 1) Riel de actuadores, bomba y válvula en bajo: lo primero, igual que producción. */
	banco_act_init();

	/* 2) VCC conmutado apagado, pines sin uso desconectados, P1.00 en bajo y SPI de la microSD suspendido. */
	vcc_init();
	unused_pins_init();
	banco_alim_init();

	/* 3) Árbitro del bus I2C (queda suspendido: VCC está apagado). */
	i2c_bus_init();

	/* 4) Parámetros (valores de producción) y actuadores con esos valores. */
	banco_param_init();
	banco_act_reapply();

	/* 5) Botones, interfaz (LED rojo y buzzer), señales del SAADC, bus I2C, microSD, núcleo y BLE. */
	banco_io_init();
	banco_ui_init();
	banco_ecg_init();
	banco_sen_init();
	banco_i2c_init();
	banco_sd_init();
	banco_core_init();
	banco_ble_init();

	LOG_INF("Holter BANCO %d.%d.%d listo: todo apagado, esperando al Nodo de banco", HOLTER_FW_MAJOR,
		HOLTER_FW_MINOR, HOLTER_FW_PATCH);
	return 0;
}
