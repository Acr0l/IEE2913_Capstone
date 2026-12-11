# Histórico de la SD en el Nodo cuidador (estado actual)

**Objetivo.** El cuidador ve en su computador **todo** lo que la SD del Holter va grabando, sin esperar a que termine el monitoreo:

- datos crudos de ECG y de presión;
- datos medidos por el Holter (PAM/PAS/PAD, alarmas, fallas, batería, eventos de la SD).

El ECG y la presión del monitor en vivo siguen siendo **solo en vivo**. El histórico se copia aparte, con **prioridad mínima** en todo el camino, y se muestra en la sección **Registro de la sesión** del dashboard.

## 1. Arquitectura elegida (y descartadas)

| Opción | Problema | Decisión |
|---|---|---|
| Transmitir el crudo en vivo además de Fast_Telemetry | Duplica tráfico y no recupera nada tras una desconexión | Descartada |
| Guardar en el Nodo (LittleFS del ESP32) | Quedan ~1,3 MB libres (< 1 h de registro); 320 KB de RAM | Descartada. Una microSD en el Nodo sería cambio de hardware (mejora futura) |
| **Tirar de la SD bajo demanda.** La SD es la fuente de verdad, el Nodo retransmite sin guardar y el **navegador del computador** guarda y procesa | El navegador debe estar abierto para copiar | **Elegida** |

```
navegador ──POST /api/sync {session, file, from, prio}──▶ Nodo (ESP32)
Nodo ──SD_Sync_Request (13 B, de a 8 tramas)──────────▶ Holter: el hilo SD lee del archivo en curso
Holter ──SD_Sync_Data (fragmentos de la trama)────────▶ Nodo: rearma la trama de 512 B y valida el CRC
Nodo ──WebSocket binario (527 B por trama)────────────▶ navegador: IndexedDB, procesamiento local, "Registro de la sesión"
```

- **Quién recuerda qué tiene: el navegador.** Calcula qué le falta de cada archivo y lo pide. El Nodo no guarda estado del histórico: si se reinicia, el navegador vuelve a pedir.
- **Dónde quedan los datos.** En la IndexedDB del navegador, es decir, en el perfil del navegador dentro del computador del cuidador. El botón **Exportar .BIN** descarga un archivo **idéntico** al de la tarjeta, que se guarda en la carpeta que el cuidador elija y se lee con `python/read_holter.py`.
- **Por qué no se escribe directo en una carpeta.** La API de archivos del navegador (File System Access) exige HTTPS, y el Nodo sirve `http://192.168.4.1`. Si se quiere copia automática a una carpeta, el mismo protocolo (POST `/api/sync` + WebSocket binario) se puede consumir con un script de Python en el computador.

## 2. Cómo sabe el Holter qué enviar, y qué pasa si algo no llega

**El Holter no decide nada ni envía nada por su cuenta.** Solo responde pedidos concretos: "del archivo *(sesión, archivo)*, dame *N* tramas desde la trama *k*" (en orden) o "desde el rango *r* del índice prioritario". Cada trama de 512 B tiene un número fijo: su posición en el archivo (trama *k* = bytes 512·*k* a 512·*k*+511), así que pedir una trama es solo un `fs_seek` + `fs_read`.

| Quién | Qué sabe | Qué hace |
|---|---|---|
| Navegador | Qué tramas tiene guardadas: `from` = primera trama que le falta en orden, `prio` = primer rango que le falta del índice prioritario | Las anuncia con `POST /api/sync` al conectarse, al cambiar de archivo y si la copia se traba |
| Nodo | Lo pedido por el navegador y lo que anuncia el Holter en `Slow_Telemetry` (tramas escritas, tamaño del índice) | Pide de a 8 tramas, **una petición en vuelo** a la vez; valida orden y CRC de cada trama |
| Holter | El archivo y el índice prioritario en RAM | Lee y envía exactamente lo pedido |

**Pérdidas y reintentos (todo lo pide el receptor):**

1. Cada fragmento lleva el número de trama, el desplazamiento y un `tag` del pedido. El Nodo rearma la trama; si falta un fragmento, llega desordenado o el CRC no cuadra, la trama se descarta.
2. Si la trama recibida no es la que el Nodo esperaba (se perdió una), el Nodo **vuelve a pedir de inmediato desde la primera que falta**. El `tag` nuevo hace que lo que quedaba en vuelo del pedido viejo se ignore.
3. Si no llega nada en 4 s (`SYNC_STALL_MS`), el Nodo repite el pedido desde la primera que falta.
4. El navegador valida otra vez el CRC. Si en 12 s **lo copiado no avanza** teniendo algo pendiente, vuelve a enviar `POST /api/sync` con lo que le falta. Se mide el avance de cada cola por separado (el contiguo del ECG y el rango prioritario), no la llegada de tramas: con la sesión en vivo siempre llegan tramas nuevas, y un hueco quedaba sin reparar. Mientras lo prioritario avanza, que el ECG esté quieto es normal y no cuenta. El pedido repetido reenvía desde el hueco hacia adelante (el protocolo no pide rangos sueltos); lo que ya estaba guardado se salta solo y el navegador vuelve a pedir desde lo siguiente que le falta.
5. **Holter:** cada notificación del histórico ocupa un permiso (a lo sumo 2 en vuelo) que se devuelve cuando el controlador confirma el envío. Si el enlace cae con notificaciones en vuelo, Zephyr **no** llama a esa confirmación, y el permiso se perdía. Tras una o dos desconexiones en plena copia, el hilo de envío quedaba esperando para siempre: el Nodo pedía, el Holter leía de la SD, pero no salía nada (síntoma: tras reconectar el Nodo, el % copiado bajaba a medida que el archivo crecía). Corregido: los permisos se reponen al conectar y al desconectar, y también si pasan 4 s con el enlace vivo y sin ninguna confirmación.
6. Al **borrar de este equipo** la sesión que se está grabando, el navegador vuelve a pedirla desde cero de inmediato. Tras una recarga de la página o un reinicio del Nodo, el navegador recalcula `from` y `prio` desde la IndexedDB y sigue sin duplicar.

## 3. Orden de la copia

**Dos colas, la de presión y eventos primero.** Con una sola cola en orden de archivo, un navegador abierto con 8 h de atraso recibiría primero la hora 0 (ECG, con alguna trama de presión intercalada cada ~30 min) y lo reciente al final: el gráfico de presión completo tardaría casi una hora en completarse.

- **Índice prioritario.** Al escribir, el hilo SD anota en RAM el número de cada trama que **no** es ECG (encabezado, presión, eventos, cierre), en orden: `prio_index[r]` = número de trama del rango *r*. Son ~1 600 tramas en 24 h (~3 % del archivo). El tamaño viaja en `Slow_Telemetry` (`sd_prio`).
- **Pedido op 2** (`SD_Sync_Request`): "dame los rangos *r*..*r*+*n*". El Holter hace un `fs_seek` por trama (no son consecutivas) y cada fragmento lleva el rango.
- **Nodo:** mientras falten rangos prioritarios, los pide antes que el ECG. Entre lotes vuelve a mirar: una trama de presión nueva (ciclo en curso) interrumpe la copia del ECG en el siguiente lote.
- **Navegador:** procesa lo prioritario **en orden de rango** apenas llega (ciclos de presión, resultados del Holter, alarmas, eventos). El ECG sigue llegando en orden de archivo, desde la primera trama que falte hacia el final, y su procesamiento salta las tramas que ya procesó el camino prioritario.
- **Desborde del índice** (> 4 096 tramas no ECG, ~2,5 días): lo que pasó del índice se copia por el camino en orden, junto con el ECG. No se pierde nada (bit 15 de `sd_prio`).
- **Holter con firmware anterior** (sin índice): el Nodo y el navegador vuelven solos al orden de archivo.

**Efecto en los gráficos completos.** Con 8 h de atraso:

- la **presión completa y los eventos** están en el navegador en ~1–2 min (~16 ciclos × 30 tramas);
- el **ECG** se completa de izquierda a derecha (inicio → final). El navegador muestra la zona no copiada como "ECG por copiar". La FC por minuto del navegador del ECG crece con él.

El ECG se copia en orden, del inicio al final. Una alternativa es copiarlo del final hacia atrás (lo reciente primero): el protocolo ya lo permite (cada trama trae su número), pero el procesamiento de FC por minuto del navegador, que es secuencial, habría que adaptarlo.

## 4. Protocolo

**Slow_Telemetry** mide 42 B (los bytes 31-33 son el estado del borrado de la microSD, ver `DIAGNOSTICO_SD.md`; los 34-35, la causa del último reinicio, ver `reset_diag.h`; los 36-41, el resultado del último intento de presión y la próxima medición, ver `ble_gatt.h`). Los bytes del histórico son:

- `[20-23]` `sd_session` u32: hora de inicio de la sesión; 0 si no hay archivo legible;
- `[24]` `sd_file` u8: archivo dentro de la sesión; +1 por cada reapertura tras un error;
- `[25-28]` `sd_frames` u32: tramas de 512 B completas ya escritas;
- `[29-30]` `sd_prio` u16: tramas en el índice prioritario; bit 15 = índice desbordado.

Con MTU sin negociar el Holter manda 20 B. El Nodo acepta 19, 20, 29 (sin índice), 31, 34, 36 y 42 B.

**SD_Sync_Request** (escritura, UUID `…0009`), 13 B:
`op u8 | session u32 | file u8 | start u32 | count u16 | tag u8`

- `op` 1: tramas `start`..`start+count−1` en orden; `op` 2: rangos `start`.. del índice prioritario; `op` 0: cancelar.
- `count` se acota a 16 tramas y a lo ya escrito.
- Cada pedido reemplaza al anterior.
- Errores ATT: 0x0D (longitud), 0x13 (otro archivo o fuera de rango), 0x82 (sin archivo abierto).

**SD_Sync_Data** (notificación, UUID `…000a`):
`tag u8 | trama u32 | offset u16 | rango u32 | datos` (11 B de cabecera; rango = 0xFFFFFFFF en el camino en orden). Con MTU 247 caben 233 B de datos por fragmento: una trama son 3 notificaciones.

**WebSocket.** Además del JSON de siempre, viajan mensajes binarios de 527 B (versión 2):
`'S' | 2 | session u32 | file u8 | trama u32 | rango u32 | 512 B`.

El JSON agrega:

- `sd_session`, `sd_file`, `sd_frames`, `sd_prio`, `sd_prio_over`;
- `sync {target, session, file, next, pnext, active, bps}`.

**HTTP:** `POST /api/sync {"session","file","from","prio"}`. No pide PIN porque es solo lectura.

## 5. Prioridad baja de punta a punta

- **Holter, hilo SD.** Lee del archivo solo **después** de procesar comandos, eventos, datos y temporizadores, y solo si su cola de datos tiene ≤ 4 ítems. La grabación de la sesión siempre manda.
  - Lee con el mismo handle de escritura y vuelve al final del archivo.
  - En orden: una ida y vuelta de `fs_seek` por lote de hasta 4 tramas (en FatFs cada seek recorre la cadena de clusters). Prioritario: un seek por trama, pero son pocas.
  - La prueba en PC comprueba que el archivo queda **byte a byte idéntico** aunque se lea en medio de la grabación, por los dos caminos.
- **Holter, hilo de envío** (`PRIO_SD_SYNC_THREAD`, el de menor prioridad del sistema).
  - Mantiene a lo sumo **2 notificaciones sin confirmar**, así la telemetría en vivo y las alarmas siempre encuentran buffers ATT.
  - Sin buffer, espera 20 ms y reintenta.
- **Nodo.**
  - Pide al Holter solo cuando la cola de comandos del cuidador está vacía, con un pedido en vuelo a la vez.
  - Reenvía al navegador después del JSON en vivo y solo si la cola del WebSocket tiene lugar (a lo sumo 8 tramas por ciclo de 200 ms).
  - Sin clientes WebSocket, no pide nada.

## 6. Volumen, paquetes y tiempo

| Magnitud | Valor |
|---|---|
| Volumen por sesión de 24 h | ECG 86 400 tramas (44 MB) + presión ~1 400 (0,7 MB) + eventos ~200 (0,1 MB) ≈ **45 MB**, ~520 B/s en promedio |
| Fragmentos BLE por trama | 3 (233 + 233 + 46 B de datos, 14 B de cabecera ATT + propia cada uno): ~90 % de eficiencia |
| Pedidos | 1 escritura de 13 B cada 8 tramas (4 KB) |
| Caudal BLE teórico | Intervalo de 30–50 ms, DLE de 251 B (activado: `CONFIG_BT_CTLR_DATA_LENGTH_MAX=251` + `bt_conn_le_data_len_update`), 2 en vuelo: ~2 notificaciones por evento ≈ **10–12 KB/s** |
| Caudal esperado | El ESP32 comparte su radio con el AP WiFi, por lo que se estima **4–7 KB/s** (a medir en banco) |
| Presión y eventos con 8 h de atraso | ~500 tramas ≈ 250 KB: **~1 min** |
| ECG: ponerse al día (a 5 KB/s netos de lo en vivo) | 1 h de atraso ≈ 7 min; 8 h ≈ 55 min; 24 h ≈ 2,7 h |
| Al día | ~0,5 KB/s: ~10 % de la capacidad del enlace |
| Tráfico en vivo | Fast_Telemetry 510 B/s + Slow 31 B/s: sin cambios |

El panel de Monitoreo y la cabecera del Registro muestran por separado el avance de la **presión** (rangos copiados / total) y del **ECG** (porcentaje, minutos que faltan, caudal y tiempo estimado).

## 7. RAM

| Dónde | Qué | Bytes |
|---|---|---:|
| Holter | Índice prioritario (4 096 × u32) | 16 384 |
| Holter | Cola de tramas leídas (4 × 524) | 2 096 |
| Holter | Buffer de lectura del hilo SD + trama del hilo de envío + fragmento | ~1 300 |
| Holter | Pila del hilo de envío | 1 024 |
| Holter | Buffers ACL/ATT de TX extra (8 + 8) | ~2 500 |
| **Holter total** | | **≈ 23 KB (≈ 9 % de 256 KB)** |
| Nodo | Cola de tramas (8 × 528), reensamblado, mensaje estático | ~5,8 KB |
| Nodo | Mensajes en cola del WebSocket, peor caso (8 × 527 B × 3 clientes) | 12,6 KB de heap |
| Navegador | IndexedDB: tramas (≈ 45 MB/día) + derivados (≈ 1,5 MB/día) | |
| Navegador | Memoria de la página: procesa de a 600 tramas; el visor de ECG guarda hasta 2 400 tramas leídas | ~1,2 MB |

Si la RAM del Holter aprieta, `SD_PRIO_INDEX_MAX` = 2 048 (8 KB) alcanza para ~30 h; lo que exceda se copia en orden.

## 8. Robustez

- **Integridad de punta a punta.** El CRC de cada trama se valida en el Nodo, al rearmarla, y en el navegador. Lo exportado es idéntico a la SD (prueba `test_holter_db.js`, por el camino en orden y por el prioritario + ECG).
- **Pérdidas.** Ver §2: el Nodo vuelve a pedir **de inmediato** desde la primera faltante; sin avance, a los 4 s en el Nodo y a los 12 s en el navegador.
- **Reanudación.** Tras una desconexión BLE o WiFi, una recarga de la página o un reinicio del Nodo, se sigue desde lo primero que falte en cada cola, sin duplicar. Los derivados se recalculan desde el minuto en curso.
- **Varios navegadores.** Cada uno guarda todo lo que recibe, sin importar el orden. El último pedido gana y todos convergen.
- **Reapertura de la SD tras un error.** Es un archivo nuevo (`sd_file` + 1) de la misma sesión, con su propio índice. El navegador lo copia aparte y el registro los une.

## 9. Limitaciones conocidas

- Solo se puede leer el **archivo que se está grabando**: en Reposo la SD no tiene alimentación. Lo que falte copiar al detener queda solo en la tarjeta.
  - Al **Detener**, el dashboard avisa si faltan más de ~1 min de registro.
  - La última trama parcial (≤ 1 s de ECG) se copia cuando se completa.
- La copia avanza **solo con la página abierta**: sin HTTPS no hay service worker que la mantenga en segundo plano.
- El navegador puede borrar su almacenamiento si el usuario limpia los datos del sitio. Se recomienda **Exportar .BIN** al final de cada sesión.
- Sin seguridad (prototipo): `/api/sync` no pide PIN y el BLE no está emparejado.

## 10. Procesamiento y vista local (navegador)

`data/holter_db.js` (procesamiento) y `data/record.js` (vista):

- **ECG.** Filtro de 0,5–40 Hz + notch de 50 Hz de **fase cero** (ida y vuelta). Detector de QRS de Pan-Tompkins con umbrales adaptativos, búsqueda hacia atrás y descarte de ondas T. FC por minuto con mediana y rango p10–p90, minutos con electrodo suelto marcados.
- **Presión.** Por cada ciclo: cero del ciclo (segundo de auto-cero grabado al inicio), curva de manga en mmHg con la calibración del encabezado v3, oscilaciones y estimación oscilométrica local con el **mismo método** que el Holter, mostrada junto al resultado del Holter.
- **Eventos.** Catálogo completo de la SD (mismos textos que `read_holter.py`), con los nombres de alarma del Nodo.
- **Vista "Registro de la sesión":**
  - *Presión completa*: todos los ciclos uno tras otro con el tiempo entre ciclos **comprimido** en un separador "+N min" (24 h con un ciclo cada 30 min ocupan ~1 h de eje en vez de 24 h), con una franja en tiempo real para ubicarlos;
  - *ECG completo*: navegador de toda la sesión con ventana arrastrable y trazo en una sola fila donde la ventana es el zoom (5 s a 5 min), en papel de 25 mm/s. La hora de cada muestra sale de su índice (`hora = ancla + idx/250`); el ancla se acota con la hora entera de las tramas, con error < 1 s;
  - *Eventos* con acceso al ECG de cada uno.

## 11. Pruebas en el PC

- **`tests/test_storage_sd.c`** (Holter):
  - lectura del histórico en orden y por el índice prioritario en medio de la grabación (rangos en orden, solo tramas no ECG, idénticas al archivo);
  - validación de pedidos, reemplazo y cancelación.
- **`test/host/test_nodo_host.cpp`** (Nodo):
  - CRC;
  - rearmado de fragmentos (orden, CRC malo, fuera de orden, rango);
  - control de pedidos (prioritario antes que el ECG, lotes, pérdidas, trabas, cambio de sesión);
  - JSON.
- **`test/test_holter_db.js`:**
  - formato;
  - FC por minuto (72 y 96 lpm sintéticos);
  - estimación oscilométrica local (inflado a 180, desinflado a 3 mmHg/s);
  - sincronización con tramas desordenadas, perdidas y corruptas;
  - **copia prioritaria**: ciclo y eventos completos antes de cualquier ECG, sin duplicados al llegar el ECG;
  - **hueco con el Holter grabando** (se pierden una trama de ECG y una de presión mientras siguen llegando nuevas) y **borrado de la sesión en vivo**: se vuelve a pedir y el .BIN exportado queda idéntico;
  - export idéntico;
  - recarga y borrado.
- **`test/test_record_ui.js`:** dashboard real + registro en jsdom con IndexedDB simulada: barra de alarmas por prioridad, presión antes que el ECG, navegación del ECG (ventanas, arrastre, navegador, eventos, "Ir a"), presión completa con dos ciclos separados por 30 min (eje comprimido, separador "+29 min").

**Pendiente de banco:**

- caudal real con el AP WiFi activo (y si conviene `SD_SYNC_MAX_INFLIGHT` = 3);
- uso de CPU del hilo SD al ponerse al día con un archivo de 24 h (en el camino prioritario hay un seek por trama);
- que Fast_Telemetry no pierda paquetes mientras se copia el histórico (contador de huecos del dashboard).
