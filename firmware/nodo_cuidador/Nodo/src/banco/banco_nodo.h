#pragma once
#include <stdint.h>
#include <stddef.h>

// ============================================================
//  Nodo de BANCO (env "banco" de platformio.ini): puente transparente entre el dashboard de pruebas
//  (data_banco/) y el firmware de banco del Holter (MCU/banco, banco.conf).
//
//  El Nodo NO interpreta el protocolo: reenvía cada notificación del Holter al WebSocket como mensaje binario
//  [canal][payload] y cada mensaje binario del navegador a la característica CMD. Toda la decodificación vive en
//  el navegador (data_banco/banco_proto.js), así que agregar una prueba nueva no exige volver a flashear el ESP32.
//  Lo único que el Nodo conoce del contenido:
//    - PARO (op 0x00): pasa adelante de la cola de órdenes;
//    - keepalive: el texto "k" del navegador se reenvía como op 0x01 sin respuesta (a lo sumo uno cada
//      BANCO_KA_MIN_GAP_MS, aunque haya varias pestañas);
//    - una orden que no llega al Holter se responde aquí con rc BANCO_RC_NODO, para que el navegador no espere.
//
//  Contrato: MCU/banco/banco_proto.h (las constantes de abajo son su espejo; mantener en sincronía).
// ============================================================

// ---- Servicio GATT del banco (base 9c9b00xx; el de producción es 9c9a00xx) ----
#define BANCO_SERVICE_UUID     "9c9b0001-330c-4a4b-93b1-6a1a2e6f0a01"
#define BANCO_CMD_UUID         "9c9b0002-330c-4a4b-93b1-6a1a2e6f0a01"
#define BANCO_RESP_UUID        "9c9b0003-330c-4a4b-93b1-6a1a2e6f0a01"
#define BANCO_STATUS_UUID      "9c9b0004-330c-4a4b-93b1-6a1a2e6f0a01"
#define BANCO_STREAM_UUID      "9c9b0005-330c-4a4b-93b1-6a1a2e6f0a01"
#define BANCO_LOG_UUID         "9c9b0006-330c-4a4b-93b1-6a1a2e6f0a01"
#define BANCO_DEVICE_NAME      "Holter-BANCO"

#define BANCO_MIN_ATT_MTU      200
#define BANCO_NOTIFY_MAX       (BANCO_MIN_ATT_MTU - 3)
#define BANCO_CMD_MAX          64

// Canales del WebSocket (primer byte de cada mensaje binario Nodo -> navegador).
#define BANCO_CH_RESP          1
#define BANCO_CH_STATUS        2
#define BANCO_CH_STREAM        3
#define BANCO_CH_LOG           4

#define BANCO_OP_PARO          0x00
#define BANCO_OP_KEEPALIVE     0x01
#define BANCO_RC_NODO          (-7)

// ---- Access Point del banco (distinto del de producción para no confundirlos) ----
#define BANCO_AP_SSID          "banco_g2"
#define BANCO_AP_PASSWORD      "clave_segura"   // >= 8 caracteres (WPA2)
#define BANCO_AP_CHANNEL       1

// ---- Tiempos ----
#define BANCO_KA_MIN_GAP_MS     500    // keepalive hacia el Holter: a lo sumo uno cada esto
#define BANCO_NODO_JSON_MS      1000   // estado del propio Nodo hacia el navegador
#define BANCO_RSSI_PERIOD_MS    2000

// ---- Mensajes entre tareas ----
struct BleToWs {            // notificación del Holter -> WebSocket
    uint8_t ch;
    uint8_t len;
    uint8_t data[BANCO_NOTIFY_MAX];
};

struct WsToBle {            // orden del navegador -> CMD del Holter
    uint8_t len;
    bool    noResp;         // keepalive: escritura sin respuesta
    uint8_t data[BANCO_CMD_MAX];
};

// Respuesta sintética [seq][op][rc i8][errno i16] para una orden que no llegó al Holter (tamaño 5).
static inline size_t banco_nodo_fail_resp(const WsToBle& cmd, uint8_t out[5]) {
    out[0] = cmd.len > 0 ? cmd.data[0] : 0;
    out[1] = cmd.len > 1 ? cmd.data[1] : 0;
    out[2] = (uint8_t)(int8_t)BANCO_RC_NODO;
    out[3] = 0;
    out[4] = 0;
    return 5;
}
