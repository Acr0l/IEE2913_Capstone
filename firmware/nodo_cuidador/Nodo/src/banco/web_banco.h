#pragma once

// AP "banco_g2", dashboard de banco (data_banco/ en LittleFS) y WebSocket /ws (Núcleo 1):
//   Nodo -> navegador: binario [canal][payload] con cada notificación del Holter; texto JSON con el estado del Nodo.
//   navegador -> Nodo: binario = una orden para CMD; texto "k" = keepalive.
void web_banco_start();
