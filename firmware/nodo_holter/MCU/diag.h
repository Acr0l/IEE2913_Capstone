#ifndef DIAG_H_
#define DIAG_H_

#include <stdint.h>
#include <stdbool.h>

/* ============================================================================
 *  diag.h — Diagnóstico por puerto serial (solo con CONFIG_HOLTER_DIAG=y; fragmento diag.conf).
 *
 *  Herramienta de PRUEBA, no para sesiones reales. Vuelca por printk (USB CDC / UART de la
 *  consola), en líneas CSV de texto, todo lo necesario para evaluar la calidad de la señal de ECG,
 *  el uso de memoria y CPU, los cuellos de botella y la calidad del enlace BLE. Cada línea empieza
 *  con una letra de tipo; todas (salvo D y F) llevan como 2º campo `up_ms` (k_uptime del MCU).
 *  El formato completo se autodescribe con las líneas "#COLS" que el módulo repite cada 60 s.
 *
 *      D  ECG crudo (código ADC), 25 muestras/línea    T  hora (RTC), sesión, índice de muestra
 *      F  ECG filtrado (cadena de producción)          S  estadística de ECG por segundo
 *      B  onda R detectada                             P  estado del detector de producción
 *      C  tiempos y cuellos de botella                 L  estado del enlace BLE
 *      X  notificaciones BLE enviadas / completadas    M  memoria
 *      K  hilos: pila y CPU                            Q  pools de buffers BLE (net_buf)
 *      G  estado general                               E  eventos
 *
 *  Con CONFIG_HOLTER_DIAG=n todas las funciones son macros vacías y no queda código en el firmware.
 *  Los ganchos nunca bloquean: si una cola está llena se cuenta el descarte (columna drop_* de C).
 * ============================================================================ */

#ifdef CONFIG_HOLTER_DIAG

#include <cmsis_core.h>

/* Contador de ciclos de CPU (DWT->CYCCNT, 64 MHz en el nRF52840). Lo habilita diag_init().
 * Solo para medir intervalos con la CPU despierta (ISR -> hilo, duración de un procesamiento). */
#define DIAG_CYC_PER_US   64U

static inline uint32_t diag_cyc(void)
{
	return DWT->CYCCNT;
}

/* Estado del detector de producción (ecg_analysis.c), publicado ~1 vez por segundo. */
typedef struct {
	uint16_t hr;           /* g_telemetry.heart_rate_bpm (0 = sin FC) */
	uint8_t  electrode;    /* g_telemetry.electrode_status (0 = ok, bit0/bit1 = lead-off) */
	uint8_t  learning;     /* 1 mientras el detector está en su fase de aprendizaje */
	int32_t  spk;          /* pico medio de derivada de los QRS (cuentas/muestra) */
	int32_t  nrm_x100;     /* piso de ruido |derivada| entre latidos x100 */
	int32_t  thr_x10;      /* umbral efectivo de detección x10 */
	uint32_t beats;        /* latidos detectados (acumulado de la sesión) */
	uint32_t rr_reject;    /* R-R descartados por la compuerta de mediana (acumulado) */
	uint32_t rng_reject;   /* FC descartadas por fuera de [ECG_HR_MIN_BPM, ECG_HR_MAX_BPM] */
	uint32_t rr_count;     /* R-R en el historial de la mediana */
	uint32_t since;        /* muestras desde el último cruce de umbral */
	uint32_t sat_run;      /* racha actual de muestras saturadas del ADC */
	uint32_t noise_run;    /* acumulador de ruido (0..ventana de 5 s): ver ECG_Q_* en app_config.h */
} diag_ecg_prod_t;

/* Banderas de diag_ecg_sample(). */
#define DIAG_ECG_F_SAT    0x01   /* la muestra cruda está saturada */
#define DIAG_ECG_F_NOISE  0x02   /* muestra juzgada ruidosa (spk/nrm bajo ECG_Q_SNR_MIN, saturación o salto reciente) */

/* Tipos de notificación BLE. */
typedef enum {
	DIAG_NTF_SLOW = 0,
	DIAG_NTF_FAST,
	DIAG_NTF_ALARM,
	DIAG_NTF_KINDS,
} diag_ntf_t;

/* Instantánea del enlace BLE (la llena ble_gatt_diag_link()). Campo en 0 = no disponible. */
#define DIAG_RSSI_NA   (-128)
typedef struct {
	bool     connected;
	uint16_t interval;     /* pasos de 1.25 ms */
	uint16_t latency;
	uint16_t timeout;      /* pasos de 10 ms */
	uint16_t mtu;          /* ATT_MTU vigente */
	uint8_t  phy_tx;       /* 1 = 1M, 2 = 2M, 4 = Coded */
	uint8_t  phy_rx;
	uint16_t dl_tx;        /* longitud máxima de datos del enlace, bytes */
	uint16_t dl_rx;
	int8_t   rssi;         /* dBm; DIAG_RSSI_NA si el controlador no lo entrega */
} diag_ble_link_t;

/* Crea los hilos del módulo y habilita el contador de ciclos. Una vez, desde main(), con todos los
 * demás hilos ya creados y ANTES de state_machine_finish_boot() (que borra la causa de
 * reset que se informa en "#BOOT"). */
void diag_init(void);

/* Línea de evento "E,up_ms,<texto>". Segura desde cualquier hilo (no desde una ISR). */
void diag_event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- ECG (los llama el hilo de Análisis, salvo session_start/stop: máquina de estados) ---- */
void diag_ecg_session_start(void);
void diag_ecg_session_stop(void);
void diag_ecg_sample(int16_t raw, float filtered, uint8_t flags);
void diag_ecg_skip(uint32_t samples);                  /* muestras que NO llegaron (hueco) */
void diag_ecg_beat(uint32_t nr, uint16_t hr);          /* onda R: R-R en muestras y FC vigente */
void diag_ecg_prod(const diag_ecg_prod_t *p);
void diag_ecg_batch(uint32_t isr_cyc, uint32_t start_cyc, uint32_t end_cyc);
void diag_ecg_mutex_wait(uint32_t cycles);             /* espera por g_telemetry_mutex al publicar */
void diag_ecg_packet_ready(void);                      /* paquete Fast_Telemetry listo (sem give) */

/* ---- BLE (ble_gatt.c) ---- */
void diag_ble_fast_submit(void);                       /* el hilo BLE despertó para notificar */
void diag_ble_ntf_result(diag_ntf_t kind, int rc, uint32_t t0_cyc);  /* t0 = k_cycle_get_32() */
void diag_ble_ntf_done(void);                          /* completó la transmisión de una notificación */
void diag_ble_ntf_skip_mtu(void);                      /* Fast_Telemetry omitida: MTU insuficiente */
void diag_ble_ccc(diag_ntf_t kind, uint16_t value);    /* el central (des)suscribió una característica */
void diag_ble_connected(void);
void diag_ble_disconnected(uint8_t reason);

#else /* !CONFIG_HOLTER_DIAG */

#define diag_init()                do { } while (0)
#define diag_event(...)            do { } while (0)
#define diag_ecg_session_start()   do { } while (0)
#define diag_ecg_session_stop()    do { } while (0)
#define diag_ecg_sample(...)       do { } while (0)
#define diag_ecg_skip(...)         do { } while (0)
#define diag_ecg_beat(...)         do { } while (0)
#define diag_ecg_prod(...)         do { } while (0)
#define diag_ecg_batch(...)        do { } while (0)
#define diag_ecg_mutex_wait(...)   do { } while (0)
#define diag_ecg_packet_ready()    do { } while (0)
#define diag_ble_fast_submit()     do { } while (0)
#define diag_ble_ntf_result(...)   do { } while (0)
#define diag_ble_ntf_done()        do { } while (0)
#define diag_ble_ntf_skip_mtu()    do { } while (0)
#define diag_ble_ccc(...)          do { } while (0)
#define diag_ble_connected()       do { } while (0)
#define diag_ble_disconnected(...) do { } while (0)

#endif /* CONFIG_HOLTER_DIAG */

#endif /* DIAG_H_ */
