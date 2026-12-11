#pragma once

// ============================================================
//  Configuración del Nodo Cuidador que conviene cambiar antes de un
//  despliegue real. Los valores actuales son de DESARROLLO: el PIN y la
//  clave del AP están en el código fuente (y por tanto en el repositorio).
// ============================================================

// Access Point local (la clave WPA2 exige >= 8 caracteres).
#define AP_SSID      "cuidador_g2"
#define AP_PASSWORD  "clave_segura"

// Canal WiFi del AP (2,4 GHz, 1..13). En zonas congestionadas conviene el menos ocupado de 1, 6 u 11
// (una app de análisis WiFi en el celular lo muestra). El 11 además no se superpone con los canales
// de anuncio del BLE (2402, 2426 y 2480 MHz), que el Nodo usa al buscar al Holter.
#define AP_CHANNEL   1

// Potencia de transmisión del AP: WIFI_POWER_11dBm, 13dBm, 15dBm, 17dBm, 18_5dBm o 19_5dBm.
// 17 dBm: con 19,5 dBm la señal del AP se vio casi indetectable en una prueba. Sobre 17 dBm el
// amplificador del ESP32 trabaja cerca de saturación y es sensible a la caída de los 3,3 V en cada
// ráfaga (~240 mA): si el regulador o la fuente no aguantan el pico, la señal sale distorsionada
// y el celular la ve débil o no la ve. La ganancia de 17 a 19,5 dBm es poca (~1,3x de alcance en
// espacio libre) y solo afecta a beacons y tasas bajas. Subir solo después de confirmar en
// hardware (RSSI a 1 m y a la distancia de uso) que la señal mejora.
// El WiFi y el BLE se turnan el mismo radio, así que la potencia WiFi no le quita tiempo al BLE.
#define WIFI_AP_TX_POWER WIFI_POWER_17dBm

// Reparto del radio con el Holter conectado (el árbitro de coexistencia del ESP32):
//   1 = prioridad BLE: el enlace con el Holter gana siempre; el WiFi usa lo que sobra y en zonas
//       congestionadas el dashboard puede ponerse lento.
//   0 = equilibrado: WiFi y BLE se reparten el radio; el dashboard responde mejor. El BLE sigue
//       con margen (intervalo de 30-50 ms y 4 s de supervision timeout). Si con 0 aparecen caídas
//       del enlace (link_drops en el dashboard), volver a 1.
// Sin el Holter conectado (buscándolo) siempre es equilibrado.
#define COEX_PREFER_BLE_WITH_LINK 0

// PIN de acceso al Modo Técnico. Se valida en el Nodo, nunca en el navegador.
#define TECH_MODE_PIN "1234"

// 1 = detener el monitoreo (POST /api/session con action "stop") exige también el PIN: sin él,
// cualquier dispositivo conectado al AP podría detenerlo. 0 = un diálogo de
// confirmación, sin PIN). Se deja en 0 porque un Detener de emergencia no debería depender de
// recordar un PIN; poner 1 antes de un uso real donde el AP no sea de confianza. El dashboard lo
// sabe por GET /api/config y pide el PIN en el diálogo de Detener.
#define REQUIRE_PIN_FOR_STOP 0

// Tras PIN_MAX_FAILS PIN erróneos seguidos, el Modo Técnico queda bloqueado
// PIN_LOCK_MS milisegundos (se responde 429 aunque el PIN sea correcto).
#define PIN_MAX_FAILS 5
#define PIN_LOCK_MS   60000
