#pragma once

// Tarea BLE del Nodo de banco (Núcleo 0): busca "Holter-BANCO", se conecta, exige el MTU, se suscribe a RESP,
// STATUS, STREAM y LOG (reenvía todo al WebSocket) y escribe en CMD las órdenes del navegador.
void puente_ble_start();
