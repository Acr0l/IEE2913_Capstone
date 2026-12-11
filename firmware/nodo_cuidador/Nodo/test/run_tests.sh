#!/bin/sh
# Pruebas del Nodo en el PC (sin ESP32). Requiere g++, node y, para el dashboard y el histórico,
# `npm i jsdom fake-indexeddb` aquí o en el directorio padre.
#   sh test/run_tests.sh
set -e
cd "$(dirname "$0")"
echo "== detección de huecos del ECG =="
g++ -std=c++11 -Wall -Wextra -I../src -o /tmp/test_ecg_gap test_ecg_gap.cpp && /tmp/test_ecg_gap
echo "== módulos reales (alarm_table, shared_state, telemetry_json) con stubs de Arduino/FreeRTOS =="
# ArduinoJson 7 (misma versión que platformio.ini); se baja una vez si no está.
AJ="${ARDUINOJSON_SRC:-/tmp/ArduinoJson/src}"
[ -d "$AJ" ] || git clone -q --depth 1 --branch v7.4.3 https://github.com/bblanchon/ArduinoJson.git /tmp/ArduinoJson
g++ -std=c++17 -Wall -Wextra -Wno-unused-parameter -Ihost -I../src -I"$AJ" -o /tmp/test_nodo_host \
    host/test_nodo_host.cpp host/impl.cpp ../src/alarm_table.cpp ../src/shared_state.cpp ../src/telemetry_json.cpp
/tmp/test_nodo_host
echo "== dashboard (index.html + app.js reales en jsdom) =="
node test_dashboard.js
echo "== histórico: formato de la SD, procesamiento local y sincronización (holter_db.js) =="
node test_holter_db.js
echo "== réplica exacta del detector de onda R del Holter (contra el firmware real: MCU/tests, make golden) =="
node test_mcu_replica.js
echo "== registro de la sesión: dashboard + presión y ECG completos en jsdom con IndexedDB simulada =="
node test_record_ui.js
echo "== registro con una sesión larga copiada (carga del hilo principal; 6 h aquí, 24-72 h a mano: node test/test_stress_registro.js 24) =="
node test_stress_registro.js 6
echo "== banco: protocolo contra el vector del firmware real (MCU: make -C tests banco) =="
node test_banco_proto.js
echo "== banco: dashboard de pruebas (data_banco/ real) en jsdom contra el Holter simulado =="
node test_banco_dashboard.js
