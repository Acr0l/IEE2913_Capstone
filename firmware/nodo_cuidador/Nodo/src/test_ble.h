#pragma once
#include <stdint.h>
#include "test_mode.h"

// ============================================================
//  Modo prueba del Nodo: registro de llegadas de Fast_Telemetry para medir la entrega de
//  paquetes y la latencia (PROTOCOLO_VALIDACION.md §5, §7.3 y §8.2). Lógica de activación en
//  test_mode.h: se enciende con los pings del dashboard abierto con ?test=1 y se apaga sola.
//
//  Salida por el serial del Nodo (115200, se graba con MCU/python/log_serial.py), SOLO con el
//  modo encendido:
//      #TEST,on / #TEST,off        cambio de estado del modo
//      R,<t_us>,<seq>              llegada de un paquete: esp_timer_get_time() al entrar al
//                                  callback BLE y contador del Holter (u16)
//  y por el WebSocket: respuesta "P,<id>,<t_us>" a cada ping y "ecg_seqs" en el JSON.
//  t_us es el reloj del Nodo (µs desde el arranque): la base de tiempo común de la prueba.
// ============================================================

extern TestModeCtl g_testMode;

// Crea la cola de llegadas. Desde setup(), antes de arrancar el BLE.
void test_ble_init();

// Primera línea del callback de Fast_Telemetry (tarea host de NimBLE). No bloquea; con el modo
// apagado retorna de inmediato. Un paquete sin contador (Holter antiguo) no se registra.
void test_ble_on_rx(int64_t t_us, bool has_seq, uint16_t seq);

// Desde Task_WS_Broadcaster (cada 200 ms): imprime por serial lo acumulado. Separado del
// callback BLE para que la escritura al puerto serie nunca demore la recepción.
void test_ble_flush_serial();

// ¿Modo prueba encendido ahora?
bool test_ble_active();
