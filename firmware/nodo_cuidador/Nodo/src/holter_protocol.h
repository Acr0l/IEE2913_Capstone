#pragma once
#include <stdint.h>

// ============================================================
//  Contrato del protocolo BLE con el Holter.
//
//  Todo lo que debe coincidir con el firmware Zephyr del Holter
//  (carpeta MCU) vive aquí: UUID, formatos y códigos de alarma. Los
//  rangos de umbral y los nombres de alarma están en alarm_table.cpp
//  (una sola tabla que también sirve el dashboard por GET /api/alarms).
// ============================================================

// ------------------------------------------------------------
//  UUID del perfil GATT. Deben coincidir EXACTAMENTE con los del
//  firmware del Holter.
// ------------------------------------------------------------
#define HOLTER_SERVICE_UUID        "9c9a0001-330c-4a4b-93b1-6a1a2e6f0a01"
#define CHAR_SLOW_TELEMETRY_UUID   "9c9a0002-330c-4a4b-93b1-6a1a2e6f0a01" // notify 1 Hz
#define CHAR_FAST_TELEMETRY_UUID   "9c9a0003-330c-4a4b-93b1-6a1a2e6f0a01" // notify 5 Hz (ECG)
#define CHAR_ALARMS_UUID           "9c9a0004-330c-4a4b-93b1-6a1a2e6f0a01" // notify
#define CHAR_ALARM_ACK_UUID        "9c9a0005-330c-4a4b-93b1-6a1a2e6f0a01" // write
#define CHAR_THRESHOLD_SETUP_UUID  "9c9a0006-330c-4a4b-93b1-6a1a2e6f0a01" // write
#define CHAR_SESSION_CONTROL_UUID  "9c9a0007-330c-4a4b-93b1-6a1a2e6f0a01" // write
// (El UUID 0008 no se usa: la hora viaja dentro de Session_Control.)
#define CHAR_SD_SYNC_REQUEST_UUID  "9c9a0009-330c-4a4b-93b1-6a1a2e6f0a01" // write: pedido de histórico
#define CHAR_SD_SYNC_DATA_UUID     "9c9a000a-330c-4a4b-93b1-6a1a2e6f0a01" // notify: tramas de la SD

// Nombre anunciado por el Holter, usado para filtrar el escaneo.
#define HOLTER_DEVICE_NAME "Holter-IEE2913"

// ------------------------------------------------------------
//  Formatos de paquete (todo Little-Endian).
//
//  Slow_Telemetry (1 Hz y una vez más en cada cambio de estado):
//    [0] battery_pct u8 (0xFF = sin dato, p. ej. en reposo)
//    [1-2] heart_rate u16 (0 = FC no válida)
//    [3] electrode u8 | [4] pump u8 | [5] valve u8 | [6] fault u8
//    [7-10] sbp f32 | [11-14] dbp f32 | [15-18] map f32
//    [19] status_flags u8  (solo si el paquete mide >= 20 B; con 19 B no hay flags)
//    [20-23] sd_session u32 | [24] sd_file u8 | [25-28] sd_frames u32
//          (con >= 29 B: archivo en curso de la SD y tramas de 512 B ya escritas;
//           sd_session = 0 si no hay archivo legible)
//    [29-30] sd_prio u16 (con 31 B: tramas no-ECG en el índice prioritario del
//          Holter; bit 15 = índice desbordado)
//    [31] estado del borrado de la SD (SD_ERASE_*) | [32-33] archivos borrados u16
//    [34] causa del último reinicio (RESET_KIND_*) | [35] detalle
//    [36] resultado del último intento de presión (NIBP_RES_*) | [37] motivo
//    [38-39] contador de intentos u16 | [40-41] s hasta la próxima medición u16
//          (0xFFFF = sin sesión planificada)
//    [42] resultado del último inicio (START_RES_*) | [43] batería medida al iniciar
//          (%, 0xFF = sin lectura) | [44] contador de inicios
//    Cada bloque se lee solo si el paquete lo trae (SLOW_TELEMETRY_*_LEN, abajo):
//    el Holter actual envía 45 B.
//
//  Fast_Telemetry (5 Hz): 102 B = ECG_SAMPLES_PER_PACKET muestras u16 (rama
//    0.5-40 Hz del Holter, con media escala de offset) + contador de paquete
//    u16 al FINAL ([100-101], módulo 65536). Un salto del contador marca un
//    paquete perdido en el Holter o en el aire. Por compatibilidad se acepta
//    también el paquete de 100 B (firmware anterior, sin contador).
//  Alarms: 1 byte con el código de la alarma.
//  Alarm_ACK: 1 byte con el código.
//  Threshold_Setup: [código u8][valor f32]. El valor siempre es un entero. El código es el de
//    una alarma con umbral (0x01..0x05, 0x11) o el de un PARÁMETRO del Modo Técnico de la sección
//    de presión (TECH_*, 0x40..0x46, más abajo). El Holter los guarda en su flash.
//
//  SD_Sync_Request (write, 13 B): op | session u32 | file u8 | start u32 | count u16 | tag u8
//    op 01 = tramas en orden desde la trama start; op 02 = tramas PRIORITARIAS (presión,
//    eventos, encabezado, cierre) desde el rango start del índice prioritario; 00 de 1 B =
//    cancelar. SD_Sync_Data (notify): [tag u8][trama u32][offset u16][rango u32][datos],
//    fragmentos de la trama de 512 B tal como está en la SD (con su CRC-16/CCITT-FALSE);
//    rango = 0xFFFFFFFF en los pedidos en orden.
//    Ver SINCRONIZACION_HISTORICO.md (carpeta MCU) y src/sd_sync.h.
//
//  Session_Control:
//    stop  = 1 B:  00
//    start = 8 B:  01 | año u16 | mes | día | hora | min | seg
//                  (hora LOCAL del navegador; el Holter la programa en su RTC)
//    erase = 1 B:  02   borra los registros (.BIN) de la microSD; solo en Reposo
//                  (con monitoreo en curso el Holter responde 0x13). El resultado
//                  llega en Slow_Telemetry[31-33]: estado (SD_ERASE_*) y archivos borrados.
//    Errores ATT del Holter: 0x0D longitud, 0x13 hora inválida, 0x82 ocupado.
//    El Nodo no los distingue (NimBLE no entrega el código): valida antes de
//    enviar y trata todo rechazo como "REJECTED". El inicio NUNCA se rechaza
//    por batería (baja o ilegible) ni porque el RTC no se deje programar.
// ------------------------------------------------------------
#define SLOW_TELEMETRY_MIN_LEN  19
#define SLOW_TELEMETRY_FLAGS_LEN 20
#define SLOW_TELEMETRY_SYNC_LEN  29
#define SLOW_TELEMETRY_PRIO_LEN  31
#define SLOW_TELEMETRY_ERASE_LEN 34   // [31] estado del borrado de la SD, [32-33] archivos borrados
#define SLOW_TELEMETRY_RESET_LEN 36   // [34] causa del último reinicio del Holter, [35] detalle
#define SLOW_TELEMETRY_NIBP_LEN  42   // [36] resultado del último intento de presión, [37] motivo,
                                      // [38-39] contador de intentos, [40-41] s hasta la próxima medición
#define SLOW_TELEMETRY_START_LEN 45   // [42] resultado del último inicio (START_RES_*), [43] batería medida
                                      // al iniciar (%, 0xFF = sin lectura), [44] contador de inicios

// Resultado del último pedido de inicio (Slow_Telemetry[42]); espejo de START_RES_* en MCU/ble_gatt.h. El
// Holter mide la batería al iniciar solo para informarla ([43]): el inicio ya no se rechaza por batería.
#define START_RES_NONE           0
#define START_RES_OK             1
#define START_RES_BATT_CRITICAL  2   // sin uso en el Holter actual (lo enviaba un firmware anterior)

// Resultado del último intento de medición de presión (Slow_Telemetry[36]); espejo de NIBP_RES_* en
// MCU/ble_gatt.h. [37] = motivo: omitida -> SDF_SKIP_*, cortada -> SDF_ABORT_*, inválida o falla de
// actuación -> estado del estimador (los mismos códigos de los eventos de la SD; textos en data/holter_db.js).
#define NIBP_RES_NONE      0
#define NIBP_RES_VALID     1
#define NIBP_RES_INVALID   2
#define NIBP_RES_ABORTED   3   // cortada: presión máxima, manga > 180 s o conversor sin muestras
#define NIBP_RES_SKIPPED   4
#define NIBP_RES_ACT_FAULT 5   // el ciclo terminó pero la presión no subió: falla del sistema de actuación (0x14)

// Causa del reinicio que precedió al arranque actual del Holter (Slow_Telemetry[34]); espejo de
// RESET_KIND_* en MCU/reset_diag.h. Con SF_INTERRUPTED dice POR QUÉ se cortó la sesión anterior.
//   [35] con WATCHDOG: checkpoints sin latido (bit0 ECG, bit1 presión, bit2 SD).
//   [35] con FATAL: (razón << 3) | hilo (razón 2 = desborde de pila, 4 = assert; ver reset_diag.h).
#define RESET_KIND_UNKNOWN   0
#define RESET_KIND_POWER     1   // corte de alimentación o caída de tensión: cable, conector, batería
#define RESET_KIND_PIN       2
#define RESET_KIND_WATCHDOG  3
#define RESET_KIND_FATAL     4
#define RESET_KIND_LOCKUP    5
#define RESET_KIND_SOFTWARE  6
#define RESET_KIND_OTHER     7

// Estado del borrado de la microSD (Slow_Telemetry[31]); espejo de SD_ERASE_* en MCU/ble_gatt.h.
#define SD_ERASE_IDLE     0
#define SD_ERASE_RUNNING  1
#define SD_ERASE_OK       2
#define SD_ERASE_FAIL     3
#define ECG_SAMPLES_PER_PACKET  50
#define FAST_TELEMETRY_SAMPLE_BYTES (ECG_SAMPLES_PER_PACKET * 2)   // 100
#define FAST_TELEMETRY_SEQ_BYTES    2                              // contador u16 LE al final
#define FAST_TELEMETRY_FULL_LEN     (FAST_TELEMETRY_SAMPLE_BYTES + FAST_TELEMETRY_SEQ_BYTES)   // 102

#define BATTERY_NO_DATA         0xFF

// Bits de Slow_Telemetry[19].
#define SF_SESSION       0x01  // sesión de monitoreo activa
#define SF_TIME_PROG     0x02  // hora programada en el RTC al iniciar
#define SF_SD_REC        0x04  // SD grabando
#define SF_SD_ERROR      0x08  // error de SD
#define SF_SETTLING      0x10  // estabilizando el ECG tras el inicio
#define SF_INTERRUPTED   0x20  // sesión interrumpida por un reinicio del Holter
#define SF_NIBP_MEASURING  0x40  // medición de presión en curso (del inicio al fin del ciclo)
#define SF_NIBP_LAST_VALID 0x80  // el último ciclo terminó con PAS/PAD/PAM válidos; SOLO significa algo
                                 // en el flanco de bajada de SF_NIBP_MEASURING (se actualiza al terminar)

// Bits de Slow_Telemetry[6] (fault_flags): reflejan las alarmas ACTIVAS del Holter,
// con o sin ACK. Espejo de FAULT_BIT_* en MCU/ble_gatt.h y de FAULT_ALARMS en app.js.
#define FAULT_BIT_OVERPRESSURE     0x01  // 0x13
#define FAULT_BIT_ACTUATOR         0x02  // 0x14
#define FAULT_BIT_LOW_BATTERY      0x04  // 0x11
#define FAULT_BIT_BAD_SIGNAL       0x08  // 0x12
#define FAULT_BIT_COMMS_LOST       0x10  // 0x15
#define FAULT_BIT_SD_FAIL          0x20  // 0x17
#define FAULT_BIT_CUFF_PRESSURIZED 0x40  // 0x16
#define FAULT_BIT_SYSTEM_FAULT     0x80  // estado de falla del Holter

#define SESSION_STOP_LEN   1
#define SESSION_START_LEN  8
#define SESSION_ERASE_LEN  1

// Rango de años aceptado por el Holter para la hora de inicio.
#define SESSION_YEAR_MIN 2024
#define SESSION_YEAR_MAX 2099

// ------------------------------------------------------------
//  Códigos de alarma (Cuadros XVIII y XIX del informe). Los nombres
//  legibles, unidades y rangos están en alarm_table.cpp.
// ------------------------------------------------------------
#define ALM_TAQUICARDIA        0x01
#define ALM_BRADICARDIA        0x02
#define ALM_SBP_ALTA           0x03
#define ALM_DBP_ALTA           0x04  // PAD alta (criterio PAD >= umbral)
#define ALM_SBP_BAJA           0x05  // hipotensión (PAS <= umbral)
// 0x06 sin uso: era la alarma manual del paciente (botón de la interfaz del Holter, eliminado).
#define ALM_LEAD_OFF           0x10
#define ALM_BATERIA_BAJA       0x11
#define ALM_MALA_CALIDAD       0x12
#define ALM_SOBREPRESION       0x13
#define ALM_FALLA_ACTUADOR     0x14
#define ALM_PERDIDA_COMMS      0x15  // la del dashboard la genera el Nodo (Task_Heartbeat); el Holter levanta
                                     // la suya con el enlace caído > 10 s en sesión y la da por terminada al reconectar
#define ALM_MANGA_PRESURIZADA  0x16  // manga presurizada > 180 s
#define ALM_FALLA_SD           0x17  // técnica: la SD no monta, falla al escribir o falta

// ------------------------------------------------------------
//  Parámetros del Modo Técnico de la sección de presión (espejo de TECH_* en MCU/app_config.h).
//  Viajan por Threshold_Setup igual que un umbral: [código u8][valor f32 entero]. Nombres,
//  rangos y valores por defecto en alarm_table.cpp. El Holter los aplica al empezar el
//  siguiente ciclo de presión (el intervalo, de inmediato) y los guarda en su flash.
//    Recta del sensor: pendiente = (0x45) / ((0x44) - (0x43)) mmHg por mV. El cero real lo
//    mide el Holter en cada ciclo (auto-cero); 0x43 es solo el extremo bajo de la recta.
// ------------------------------------------------------------
#define TECH_VALVE_INVERTED    0x40  // polaridad del pin de la válvula: 0 normal, 1 invertida
#define TECH_SBP_RATIO_PCT     0x41  // umbral sistólico del método oscilométrico, % de la amplitud máxima
#define TECH_DBP_RATIO_PCT     0x42  // umbral diastólico, % de la amplitud máxima
#define TECH_CAL_ZERO_MV       0x43  // calibración: mV del sensor con 0 mmHg
#define TECH_CAL_SPAN_MV       0x44  // calibración: mV del punto alto
#define TECH_CAL_SPAN_MMHG     0x45  // calibración: mmHg del punto alto
#define TECH_NIBP_PERIOD_MIN   0x46  // intervalo entre mediciones de presión de día, min (divide a 60)
#define TECH_CAL_MIN_SPAN_MV   20    // separación mínima entre el cero y el punto alto, mV
