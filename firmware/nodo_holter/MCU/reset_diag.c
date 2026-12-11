#include "reset_diag.h"
#include "nvs_thresholds.h"

#include <zephyr/kernel.h>
#include <zephyr/fatal.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/reboot.h>
#include <hal/nrf_power.h>
#include <string.h>

LOG_MODULE_REGISTER(reset_diag, LOG_LEVEL_INF);

/* Marca en GPREGRET2 (índice 1 de GPREGRET[]): bits 7..6 = tipo, bits 5..0 = detalle.
 *   10xxxxxx  el supervisor dejó expirar el WDT; xxx = máscara RESET_WDT_*
 *   11rrrhhh  error fatal; rrr = razón (K_ERR_* acotado a 7), hhh = hilo (RESET_THR_*) */
#define GPREGRET_IDX       1U
#define MARK_TYPE_MASK     0xC0U
#define MARK_WDT           0x80U
#define MARK_FATAL         0xC0U
#define MARK_DETAIL_MASK   0x3FU

static uint8_t last_kind = RESET_KIND_UNKNOWN;
static uint8_t last_detail;

static inline uint8_t mark_read(void)
{
	return (uint8_t)nrf_power_gpregret_get(NRF_POWER, GPREGRET_IDX);
}

static inline void mark_write(uint8_t v)
{
	nrf_power_gpregret_set(NRF_POWER, GPREGRET_IDX, v);
}

void reset_diag_init(void)
{
	uint32_t cause = 0;
	const uint8_t mark = mark_read();

	mark_write(0);   /* la marca vale para UN solo reinicio */
	(void)hwinfo_get_reset_cause(&cause);   /* RESETREAS: lo borra state_machine_finish_boot() */

	if ((mark & MARK_TYPE_MASK) == MARK_FATAL) {
		/* Error fatal registrado: manda aunque RESETREAS diga otra cosa (si el manejador se hubiera
		 * colgado, el WDT habría terminado el trabajo y RESETREAS diría DOG). */
		last_kind = RESET_KIND_FATAL;
		last_detail = mark & MARK_DETAIL_MASK;
	} else if (cause & RESET_WATCHDOG) {
		last_kind = RESET_KIND_WATCHDOG;
		last_detail = ((mark & MARK_TYPE_MASK) == MARK_WDT) ? (mark & 0x07U) : 0U;
	} else if (cause & RESET_CPU_LOCKUP) {
		last_kind = RESET_KIND_LOCKUP;
	} else if (cause & RESET_SOFTWARE) {
		last_kind = RESET_KIND_SOFTWARE;
	} else if (cause & RESET_PIN) {
		last_kind = RESET_KIND_PIN;
	} else if (cause == 0U) {
		/* RESETREAS vacío = power-on reset o brown-out: el MCU se quedó sin alimentación. */
		last_kind = RESET_KIND_POWER;
	} else {
		last_kind = RESET_KIND_OTHER;
	}

	if (last_kind == RESET_KIND_WATCHDOG || last_kind == RESET_KIND_FATAL || last_kind == RESET_KIND_LOCKUP) {
		LOG_WRN("Reinicio anterior: %s (detalle 0x%02x, RESETREAS 0x%x)", reset_diag_kind_str(last_kind),
			last_detail, (unsigned)cause);
	} else {
		LOG_INF("Reinicio anterior: %s (RESETREAS 0x%x)", reset_diag_kind_str(last_kind), (unsigned)cause);
	}
}

uint8_t reset_diag_kind(void)
{
	return last_kind;
}

uint8_t reset_diag_detail(void)
{
	return last_detail;
}

const char *reset_diag_kind_str(uint8_t kind)
{
	switch (kind) {
	case RESET_KIND_POWER:    return "alimentación (encendido o caída de tensión)";
	case RESET_KIND_PIN:      return "pin RESET";
	case RESET_KIND_WATCHDOG: return "watchdog";
	case RESET_KIND_FATAL:    return "error fatal";
	case RESET_KIND_LOCKUP:   return "CPU lockup";
	case RESET_KIND_SOFTWARE: return "software";
	case RESET_KIND_OTHER:    return "otro";
	default:                  return "desconocido";
	}
}

static uint8_t nvs_mark;   /* marca ya guardada en flash en este arranque (0 = ninguna) */

void reset_diag_late_init(void)
{
	uint8_t m = 0;

	if (nvs_reset_mark_take(&m) != 0) {
		return;
	}
	/* La marca en flash solo explica un reinicio que RESETREAS atribuye al WDT (si quedó de una falsa alarma
	 * anterior que se recuperó sola, ya se habría borrado; ver reset_diag_clear_watchdog). */
	if (last_kind == RESET_KIND_WATCHDOG && last_detail == 0U && (m & MARK_TYPE_MASK) == MARK_WDT) {
		last_detail = m & 0x07U;
		LOG_WRN("Reinicio anterior por watchdog: checkpoint(s) 0x%02x sin latido (marca en flash)", last_detail);
	}
}

void reset_diag_mark_watchdog(uint8_t stale_mask)
{
	const uint8_t m = (uint8_t)(MARK_WDT | (stale_mask & 0x07U));

	mark_write(m);
	if (nvs_mark != m) {
		nvs_mark = m;
		(void)nvs_reset_mark_store(m);   /* síncrono: quedan ~1,5 s antes del reinicio */
	}
}

void reset_diag_clear_watchdog(void)
{
	if ((mark_read() & MARK_TYPE_MASK) == MARK_WDT) {
		mark_write(0);
	}
	if (nvs_mark != 0U) {
		nvs_mark = 0U;
		nvs_reset_mark_clear();
	}
}

/* ------------------------------------------------------------------------
 *  Manejador de errores fatales (reemplaza al de NCS: CONFIG_RESET_ON_FATAL_ERROR=n en prj.conf).
 *  Hace lo mismo que el de NCS (vaciar el log y reiniciar) pero antes anota la razón y el hilo en
 *  GPREGRET2. Corre en el contexto de la excepción (pila de interrupciones), con las interrupciones
 *  bloqueadas por el kernel: nada acá puede dormir.
 * ------------------------------------------------------------------------ */
static bool name_is(const char *name, const char *prefix)
{
	return strncmp(name, prefix, strlen(prefix)) == 0;
}

static uint8_t thread_code(void)
{
	const char *name = k_thread_name_get(k_current_get());

	if (name == NULL || name[0] == '\0') {
		return RESET_THR_OTHER;
	}
	if (name_is(name, "ecg_analysis")) {
		return RESET_THR_ECG;
	}
	if (name_is(name, "nibp_control")) {
		return RESET_THR_NIBP;
	}
	if (name_is(name, "storage_sd")) {
		return RESET_THR_STORAGE;
	}
	if (name_is(name, "ble_fast_notify") || name_is(name, "ble_sd_sync")) {
		return RESET_THR_BLE_APP;
	}
	if (name_is(name, "BT") || name_is(name, "MPSL") || name_is(name, "sysworkq")) {
		return RESET_THR_BT_STACK;
	}
	if (name_is(name, "main") || name_is(name, "idle")) {
		return RESET_THR_MAIN_IDLE;
	}
	if (name_is(name, "session") || name_is(name, "ui_oled") || name_is(name, "i2c_service") ||
	    name_is(name, "lead_off") || name_is(name, "flash_write") || name_is(name, "watchdog_super")) {
		return RESET_THR_APP_OTHER;
	}
	return RESET_THR_OTHER;
}

#if !defined(CONFIG_RESET_ON_FATAL_ERROR)
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);

	const uint8_t r = (uint8_t)MIN(reason, 7U);

	mark_write((uint8_t)(MARK_FATAL | (r << 3) | thread_code()));

	LOG_PANIC();
	LOG_ERR("Error fatal %u: reiniciando", reason);
	sys_reboot(SYS_REBOOT_COLD);

	CODE_UNREACHABLE;
}
#endif
