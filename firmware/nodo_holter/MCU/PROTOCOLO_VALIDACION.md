# Protocolo de validación cuantitativa (propuesta, sin implementar)

Cinco pruebas, cada una con **una métrica principal** definida con precisión, su fuente de datos y su criterio. Todo lo que aquí se afirma sobre el firmware sale de la revisión del código (MCU y Nodo, versión del 28-10-2026).

## 0. Veredicto en una tabla

| # | Prueba | Métrica principal | Fuente de datos | Duración | Código nuevo |
|---|---|---|---|---|---|
| 1 | Calidad del ECG | **SNR en dB** (plantilla + residuo), mediana por condición | **.BIN** de la SD (firmware de producción) | 15 min (5 reposo + 5 ejercicio + 5 golpes) | Ninguno en firmware; script offline |
| 2 | Presión | **(a) Error de tasa** del desinflado y **RMS del residuo** respecto de la rampa; **(b) ruido de piso** en mmHg | **.BIN** (crudo DC/AC a 50 Hz) | 10 ciclos | Ninguno en firmware; script offline |
| 3 | RAM | **RAM ocupada pico** (estática − pila nunca tocada − heap nunca usado) | Serial `diag` (líneas M y K) + resumen del enlazador | 10 min con carga definida | Corregir un símbolo en `diag.c` |
| 4 | Latencia SD | **L_SD máx**: del último bloque de la trama en cola → `fs_write` terminado | Serial `diag` (1 línea por trama) | Los **mismos** 10 min de la prueba 3 | 2 marcas de tiempo + 1 línea `W` |
| 5 | BLE | **PDR por tramo** y **latencia** (mediana, P99, máx) MCU→Nodo→navegador | Logs del Nodo (serial) y del navegador | Los **mismos** 15 min de la sesión (§6) | Pulso GPIO en MCU, logs en Nodo y navegador |

Quedan **fuera** a propósito: exactitud de presión contra manómetro (no se puede medir sin una referencia; ver §2.1), RSSI, CPU, colas y el resto de las líneas `diag`. La prueba de alcance y tiempo estable la haces tú aparte, sin código.

---

## 1. ECG: SNR en dB

### 1.1 Qué graba el equipo (relevante para la prueba)
- La trama de ECG del .BIN lleva **el código ADC crudo** (14 bits, 250 Hz, 250 muestras = 1 s por trama), **sin filtrar**. Bit 14 = latido detectado por el firmware y bit 15 = electrodo suelto (formato v4). El índice `idx` es continuo y muestra exactamente cualquier hueco.
- Por BLE viaja otra señal: la rama de telemetría filtrada (0,5 Hz pasaaltos + FIR de 40 Hz). Para medir la calidad del **sensor** hay que usar el crudo, no lo que llega al navegador.

### 1.2 Fuente: .BIN, no CSV serial
- El .BIN es el firmware de **producción**, sin el módulo `diag` (que agrega hilos, colas y un USB activo).
- En ejercicio un cable USB al PC es impracticable y, peor, **cambia la medición**: conecta la tierra del equipo a la del PC y modifica el acople de 50 Hz, justo lo que se quiere medir.
- No pierde muestras por impresión (el serial sí puede: columnas `drop_raw`). Si faltara algo, el `idx` lo mostraría.
- El mismo archivo se puede bajar de la tarjeta o con «Exportar .BIN» del navegador (es idéntico).

### 1.3 Método con respaldo: SNR por plantilla y residuo
Un ECG real no viene con su «ruido» por separado. El método por **latido promedio alineado** (la señal es la plantilla; el ruido es el residuo de cada latido contra ella) viene de Iravanian y Tung (IEEE TBME 2002). Aldecoa Sánchez del Río et al. (CinC 2011) lo compararon con otros 13 estimadores contra un SNR conocido (−20 a +20 dB) y fue el de **mayor correlación (r = 1,00 ± 0,00)**, con todo el rango dinámico y **ventanas de 30 s** como óptimas. Su debilidad declarada: necesita las posiciones de los QRS (ver §1.6).

Se descartan otras dos definiciones conocidas:
- La del *Noise Stress Test* del MIT-BIH (`nst`, Moody et al.). Usa S = (QRS pico a pico)²/8 y N = RMS del ruido, pero exige un **registro de ruido separado**: sirve para ruido sintético, no para una medición real.
- La de 2 canales (Sci. Rep. 2024: QRS en un canal y ruido en otro). El AD8232 da **una sola derivación**.

**Procesamiento (fijo, documentado):**
1. Código → mV en el pin del ADC (`uv_per_code_x1000` del encabezado). La ganancia del AD8232 no importa: el SNR es un cociente.
2. Pasabanda **0,5–40 Hz**, Butterworth de 4º orden, **fase cero** (`filtfilt`). **Sin notch**: es la banda de la rama que ve el cuidador (pasaaltos de 0,5 Hz + FIR de 40 Hz, también sin notch), así que el 50 Hz residual cuenta como ruido, que es lo honesto.
3. Ventanas de **30 s**, sin solapamiento.
4. Ondas R detectadas **offline** (Pan-Tompkins, p. ej. `neurokit2` o `wfdb.processing.XQRS`) y refinadas con el máximo local de |x| en ±50 ms. No se usan las marcas del bit 14: llevan un retardo de unos 80 ms y son del mismo detector que se está evaluando.
5. Segmento de cada latido: **[r_i − RR̃/3, r_i + 2·RR̃/3)**, con RR̃ = mediana de los RR de la ventana. Así los segmentos cubren el ciclo cardíaco completo, sin huecos ni solapes, y el residuo incluye el ruido del segmento TP. Si el ventaneo fuera fijo, en ejercicio (RR ≈ 0,4 s) se metería el latido siguiente.
6. Plantilla: t[n] = (1/M)·Σ x_i[n] (M latidos de la ventana).
7. Potencias con corrección del sesgo por M finito:
   - P̂_n = (M/(M−1)) · (1/(M·L)) · Σ_i Σ_n (x_i[n] − t[n])²
   - P̂_s = (1/L) · Σ_n t[n]² − P̂_n/M
   - **SNR_dB = 10·log10(P̂_s / P̂_n)**

   (Sin corregir, el sesgo es de unos +0,15 dB con M = 30 y +0,3 dB a 0 dB de SNR: chico, pero gratis de eliminar.)

### 1.4 Protocolo (15 min, una sesión; detalle en §6)
- Electrodos de Ag/AgCl con gel, **nuevos**, piel preparada, la misma posición en todas las repeticiones (anotar la derivación). Mismo sujeto.
- El minuto 0 es **Iniciar**. La estabilización del AD8232 (bandera `settling`, ~2 s) solo recorta el comienzo de la primera ventana; el resto de esa ventana se usa.
- **0–5 min, reposo:** sentado, quieto, respiración normal.
- **5–10 min, ejercicio:** trote en el lugar (o cicloergómetro) a una **cadencia fija con metrónomo** (p. ej. 120 pasos/min), con braceo.
- **10–15 min, golpes:** sentado. Un golpe por segundo (metrónomo a 60/min) con el índice sobre el broche de un electrodo, con fuerza moderada y constante; se cambia de electrodo cada 1 min 40 s (RA → LA → pierna).
- Los cambios de fase son **inmediatos**, a las 5:00 y a las 10:00 exactas (cronómetro a la vista): como las ventanas de 30 s están alineadas a esos instantes, ninguna queda montada entre dos fases.
- **No se descarta ninguna ventana**: ni márgenes de transición ni ciclos de presión. Cada fase da **10 ventanas de 30 s** (30 en total). La pregunta que se responde es «la calidad del ECG **en uso real**, con las mediciones de presión incluidas». Cada ventana lleva la etiqueta `presion` (si se cruza con [`CYCLE_START`, `CYCLE_END`], eventos 11 y 12 del .BIN), para informar además el SNR con y sin presión **sin botar datos**.

### 1.5 Resultado a informar
Por condición: **mediana del SNR_dB [P25–P75]** y el rango sobre las **10 ventanas** de la fase (todas), y la diferencia ΔSNR respecto del reposo. Además, la mediana de las ventanas sin presión y la de las ventanas con presión (la misma fase, partida por la etiqueta). Como escala de lectura sirve la del NSTDB (24, 18, 12, 6, 0 y −6 dB). No existe un umbral normativo de SNR para un Holter, así que no se inventa uno.

### 1.6 Única cifra auxiliar obligatoria
Una ventana con electrodo suelto (bit 15), saturación o menos del 50 % de los latidos esperados (según la FC de las ventanas vecinas) es **no computable**. Se informa el **% de ventanas no computables** por condición. Si se omitieran sin decirlo, el SNR de «golpes» quedaría sesgado hacia arriba: justamente se descartarían las peores.

---

## 2. Presión

### 2.1 Veredicto sobre «precisión»
- La **exactitud** (error contra la presión real) **no se puede obtener del .BIN**: requiere un manómetro de referencia en T con la manga (la norma IEC 80601-2-30 exige ±3 mmHg en estática). Según `CALIBRACION_PRESION.md`, la recta se midió **sin** manómetro (VT-06 pendiente). Se recomienda **no** incluirla hasta tener la referencia.
- Lo que el .BIN sí permite medir con rigor: **seguimiento del control de desinflado** y **ruido**. Son las dos métricas siguientes.

### 2.2 Hallazgo que fija la referencia correcta
El lazo es un PI cuyo término integral es P_ref − P̂ (`nibp_defl_update`). Pero P_ref **no es una referencia externa**: en cada paso se reescribe como `p_ref = p_hat + e_int` con e_int acotado a ±10 mmHg (anti-windup), así que la referencia se arrastra junto con la presión cuando el lazo satura. Además P_ref no se graba. Por lo tanto **la referencia contra la que se evalúa es la especificación**: una rampa de **3,0 mmHg/s** (`NIBP_DEFLATE_RATE_TARGET`), no la variable interna del controlador.

### 2.3 Métrica P-A: seguimiento de la rampa (dos números, ortogonales)
Por ciclo válido, a partir del DC crudo del .BIN:
1. mmHg = (código − zero_code_del_ciclo) × mmHg/código. El zero_code se toma de la ventana de auto-cero del **mismo** ciclo, que está grabada cruda en el .BIN, y la pendiente del encabezado v3.
2. P_LP = pasabajos de **0,5 Hz**, Butterworth de 4º orden, fase cero. Quita las oscilaciones del pulso (≥ 0,67 Hz) y el rizado de la válvula a 10 Hz.
3. Ventana de evaluación W, definida por presión (no por tiempo, porque las fases no se marcan en el .BIN):
   - inicio: el primer instante después del máximo de P_LP en que P_LP ≤ P_máx − 10 mmHg (ya pasaron el arranque suave de 3 s y la rampa del duty);
   - fin: lo que ocurra primero entre P_LP = 50 mmHg y 1 s antes de que la pendiente local supere 10 mmHg/s (apertura total por término temprano o vaciado).
4. Recta de mínimos cuadrados sobre W: P_LP(t) ≈ a − r̂·t.
   - **Error de tasa:** e_r = r̂ − 3,0 mmHg/s (exactitud del lazo).
   - **Estabilidad:** RMS del residuo ε(t) = P_LP(t) − (a − r̂·t), en mmHg. Mide la oscilación o irregularidad alrededor de la rampa. Es ortogonal a e_r: el sesgo queda en la pendiente y la oscilación en el residuo.

Se informa la media ± DE de cada número sobre los ciclos. Criterio propuesto (decisión del equipo): |e_r| ≤ 0,3 mmHg/s (±10 %); la banda de falla del firmware es de 2 a 4 mmHg/s.

### 2.4 Métrica P-B: ruido de piso
En cada ciclo, el auto-cero graba en el .BIN **50 pares DC/AC (1 s)** con la manga a la atmósfera, la bomba parada y la válvula abierta, después de 3 s de asentamiento. Es la primera trama de presión del ciclo, parcial, con n = 50.
- **σ_DC** en mmHg (DE de los 50 valores × 0,02637 mmHg/código). Se combina entre ciclos como √(media de σ²).
- σ_AC con la misma ventana, en códigos y en mmHg con la ganancia nominal del encabezado (marcada TODO-CONFIRM).
- Referencia de banco existente: 1,4 mV ≈ **0,17 mmHg** (`CALIBRACION_PRESION.md`). Cuantización: 0,026 mmHg/código.
- Límite declarado: es el ruido de la electrónica y el ADC, no el del actuador. El rizado de la válvula está, filtrado, dentro del residuo de P-A.

### 2.5 Protocolo
- No existe un comando de «medir ahora». Cada sesión hace **una medición de arranque a los 60 s**. Se hacen **10 sesiones cortas** (iniciar, esperar a que termine el ciclo y detener: unos 3 min cada una), separadas por ≥ 1 min.
- Sujeto sentado, brazo apoyado a la altura del corazón, manga de la talla correcta, sin hablar ni moverse.
- Los ciclos abortados o inválidos (eventos 7 y 12) se cuentan y se informan, pero no entran en P-A.

---

## 3. RAM: la real, no la estática

### 3.1 Hallazgo: la columna `ram_static` de `diag` está mal
`diag.c` calcula `ram_static = __kernel_ram_end − __kernel_ram_start`. En el script de enlace de Zephyr para Cortex-M, `__kernel_ram_start` = **inicio de .bss** y `__kernel_ram_end = RAM_ADDR + RAM_SIZE` = **fin físico de la RAM**. El valor resulta casi los 256 KB (toda la RAM desde .bss hasta el final, **incluida la libre**) y deja afuera .data. La corrección es `_image_ram_end − _image_ram_start`. Hay que verificarla contra la línea «RAM: N B» que imprime el enlazador en el build.

### 3.2 Definición
Zephyr asigna casi todo de forma estática: pilas, colas, pools de BLE, buffers de FatFs y el heap de 8 KB (solo lo usa el framebuffer del OLED). La RAM «real» es entonces lo que **efectivamente se tocó**:

**RAM_ocupada_pico = S_prod − Σ_i u_i − u_ISR − (H − H_máx)**

- S_prod: RAM estática del build de **producción** (resumen del enlazador, sin `diag`).
- u_i: pila **nunca usada** de cada hilo, salvo `diag_sampler` y `diag_print` (columna `free_min` de K: marca de agua por relleno 0xAA, `CONFIG_INIT_STACKS`).
- u_ISR: pila de interrupciones nunca usada (`isr_free` de M).
- H, H_máx: heap total y máximo asignado (`heap_total`, `heap_max` de M).

Se informan dos números: **RAM reservada** (S_prod) y **RAM ocupada pico**, ambos en bytes y en % de 256 KB. Colas y pools cuentan como ocupados porque están reservados y son necesarios. Sesgo conocido: los ganchos de `diag` agregan un poco de pila a los hilos de Análisis y BLE, así que la estimación queda **conservadora**.

### 3.3 Por qué no promedio ni mediana
La marca de agua de la pila solo puede subir y el heap es constante después del arranque. La serie en el tiempo es una escalera monótona: su mediana es un valor intermedio sin significado físico. Lo que importa en embebido es el **pico** con el peor camino ejercitado. Por eso la prueba no es «10 min cualquiera», sino 10 min que **pasan por todos los caminos** (§3.4).

### 3.4 Sesión de carga (10 min, compartida con la prueba 4)
Build con `diag.conf`, log con `python/log_serial.py`. Los minutos son relativos al inicio de la sesión:
- 0:00: dashboard abierto (histórico de la SD sincronizando) e Iniciar.
- 1:00: medición de arranque de presión (automática).
- 4:00: se suelta un electrodo durante 15 s (alarma crítica → evento y `fs_sync` inmediato).
- 6:00: se apaga el Nodo 20 s y se vuelve a encender (desconexión, reconexión y ráfaga de puesta al día del histórico).
- 10:00: Detener (cierre del archivo).

Se toman los valores K y M **finales** (la última línea antes de Detener) para la fórmula.

---

## 4. Latencia de escritura en la SD

### 4.1 Lo que hay hoy no alcanza
`max_latency_ms` mide solo la duración de **un** `fs_write`, con resolución de 1 ms, y se informa solo en la trama de cierre. Deja afuera lo que realmente atrasa una trama: la **espera en la cola** mientras el hilo SD hace `fs_sync` (cada 5 s), atiende las lecturas del histórico para BLE, escribe otras tramas o asigna un clúster nuevo en la FAT.

### 4.2 Definición
Para cada trama de ECG o presión:

**L_SD = t(`fs_write` retorna 512) − t(se encola el ítem que completa la trama)**

- La trama de ECG se completa con el 5º bloque de 50 muestras. Medir desde ahí aísla el atraso del almacenamiento: el segundo de armado de la trama es diseño, no atraso.
- Reloj: `k_cycle_get_32()` (RTC a 32 768 Hz, **30,5 µs** de resolución). **No** se usa el DWT: se detiene cuando la CPU duerme, y el hilo SD duerme esperando al SPI.
- Las tramas de eventos quedan fuera: se agrupan hasta 5 s a propósito.

### 4.3 Qué número decide (criterio derivado del diseño, no inventado)
La cola de datos tiene 24 ítems. Solo ECG: 5 ítems/s → **4,8 s** de holgura. Con presión: 5 + 5 ítems/s → **2,4 s**. Si el hilo SD se atrasa más que eso, se pierden bloques. Criterio propuesto: **L_SD máx ≤ 1,2 s** (50 % de margen sobre el peor caso de 2,4 s), y además `dropped_ecg = dropped_prs = 0` en la trama de cierre (verificación cruzada). Se informan **máximo, P99 y mediana**.

### 4.4 Por qué no 10 s
El máximo es un evento raro. En 10 s hay unas 10 tramas, y es probable que no ocurra ninguno de los sucesos que lo producen: el cruce de clúster (con clústeres de 32 KB, uno cada 64 tramas ≈ 1 min), la recolección interna de la tarjeta (ocupado de cientos de ms, impredecible), un ciclo de presión, la ráfaga del histórico tras reconectar. Se miden los **mismos 10 min de la sesión de carga** (§3.4): unas 600 tramas de ECG y unas 30 de presión. Sin sesión extra.

### 4.5 Instrumentación mínima (bajo `CONFIG_HOLTER_DIAG`)
1. `data_item_t`: un campo `uint32_t t_enq` que se llena en `storage_put_ecg` y `storage_put_pressure`.
2. El hilo SD guarda el `t_enq` del ítem que cierra la trama y, al volver `raw_write` con éxito, llama a `diag_sd_frame(tipo, us)`.
3. `diag` imprime **una** línea por trama: `W,up_ms,tipo,lat_us`. Nada más.

---

## 5. BLE: entrega de paquetes y latencia

### 5.1 Hallazgos que condicionan la prueba
- **El paquete Fast_Telemetry no lleva marca de tiempo**: son 50 muestras y un contador `ecg_seq` u16 al final (102 B, 5 Hz). La hora de la SD (`t_unix`) es del RTC en **segundos**: no sirve para medir milisegundos. Hay que construir la base de tiempo (§5.4).
- **`ecg_seq` es una verdad de producción**: sube en exactamente 1 por paquete armado, y en 1 más por cada corte de continuidad del muestreo (`packet_break`). Esos cortes quedan registrados en el .BIN como saltos de `idx`.
- Al navegador **no le llega el contador**: el JSON del WebSocket solo trae las muestras y un booleano `ecg_gap`. En el navegador no se pueden contar paquetes sin un cambio mínimo.
- El Nodo **no reenvía al llegar el paquete**: lo hace con un **tick fijo de 200 ms** (`WS_BROADCAST_PERIOD_MS`) y en lotes de hasta 8 paquetes. Ese tick domina la latencia hacia el navegador (§5.5).
- Puntos de pérdida posibles, en orden: MCU (descarte si hay 2 notificaciones en vuelo, MTU sin negociar), enlace (desconexión: unos 20 paquetes por cada corte con supervisión de 4 s), cola ECG del Nodo (16, descarta el más antiguo), WebSocket (ciclo omitido si un cliente está lleno), navegador.

### 5.2 Por qué sí se puede contar lo que llega
No hace falta saber «cuántos llegaron» en abstracto. Gracias al contador se sabe **cuántos se produjeron**:

**N_gen = (seq_fin − seq_ini + 1) − N_breaks**

con seq desenvuelto módulo 65 536 (da la vuelta cada 3,6 h, así que en la prueba no ocurre) y N_breaks = número de saltos de `idx` en el .BIN de la misma sesión. En una sesión sana debe ser 0; si no lo es, la prueba se repite. Control de coherencia: N_gen ≈ 5 × duración (±1).

**PDR_tramo = N_únicos_recibidos_en_el_tramo / N_gen**, para tres tramos: **MCU→Nodo** (callback BLE del Nodo), **Nodo→navegador** (`onmessage`) y **extremo a extremo**. Se cuentan **únicos**, por si hubiera duplicados. La ventana va desde el primer paquete recibido después de la suscripción hasta Detener. Las desconexiones dentro de la ventana **cuentan como pérdida**, porque lo son.

**Potencia estadística (esto es lo que hace seria la cifra):** si no se pierde ningún paquete, con n paquetes solo se puede afirmar que la pérdida es < 3/n con 95 % de confianza (regla de tres). Con 15 min (4 500 paquetes), la sesión de §6: **PDR > 99,93 %**. Con 30 min (9 000) sería > 99,97 %. Si hay pérdidas, el intervalo es de Clopper-Pearson. Si se necesita la cota más estrecha, se juntan dos sesiones.

### 5.3 Definición de latencia
- **t₀(k):** el paquete k queda **listo** en el MCU: `ecg_seq++` y `k_sem_give` en `ecg_analysis.c`, apenas se procesó la muestra 50 del paquete. El tramo desde la adquisición hasta aquí (ISR → procesamiento, menos de unos ms) ya lo mide `diag` y no es enlace. Además, la **primera** muestra del paquete es 196 ms más vieja **por diseño** (paquetes de 50 muestras a 250 Hz). Se declara aparte, no se suma.
- **t₁(k):** entrada del callback `onFastTelemetry` en el Nodo.
- **t₂(k):** `onmessage` del navegador del JSON que contiene k.
- **L₁ = t₁ − t₀** (MCU→Nodo), **L₂ = t₂ − t₁** (Nodo→navegador), **L_e2e = t₂ − t₀**. Para cada una se informan **mediana, P99 y máximo**.

### 5.4 Base de tiempo común (el punto delicado)
Son tres relojes distintos: el cristal del nRF, el del ESP32 y el del PC o teléfono. Con ±40 ppm pueden divergir unos 30 ms en 10 min. Comparar marcas sueltas no es válido. **Se usa el reloj del Nodo como maestro:**

- **MCU → Nodo: cable de sincronía.** El MCU **invierte un GPIO** en t₀(k) (una línea en el hilo de Análisis, sin espera activa). Candidato: P1.10, «libre» según `app_config.h`; hay que verificarlo en la placa, porque otros pines de esa lista están cortocircuitados. Ese pin va a una entrada del ESP32, con **GND común**. Una ISR en el Nodo guarda `esp_timer_get_time()` (µs) de cada flanco. Así t₀ y t₁ quedan en el **mismo reloj**, con un error del orden de la latencia de la ISR (decenas de µs).
  - Asociar flanco y paquete sin codificar nada: el flanco n corresponde a seq s₀ + n. Offline se elige el único s₀ para el que **todas** las L₁ son > 0 (causalidad) y min(L₁) < 200 ms. Un corrimiento de −1 da latencias negativas y uno de +1 suma 200 ms a todas.
  - **Seguridad:** con el GND unido al Nodo alimentado por USB, la prueba se hace **sin paciente** (electrodos sueltos o un simulador de ECG). A la latencia no le importa el contenido del ECG.
  - Alternativa equivalente: un analizador lógico que mire el GPIO del MCU y un GPIO que el Nodo invierta al recibir.
- **Nodo → navegador: sincronización tipo Cristian/NTP por el mismo WebSocket.** Cada 1 s el navegador envía `p,<id>` y guarda t_a = `performance.now()`. El Nodo responde de inmediato `P,<id>,<esp_timer_us>`, y el navegador guarda t_b. El offset es θ = t_Nodo − (t_a + t_b)/2, con una incertidumbre de ±RTT/2. En cada bloque de 10 s se toma la muestra de **RTT mínimo** y se ajusta **θ(t) lineal** (deriva). Se informa la incertidumbre (RTT_mín/2, típicamente pocos ms en el AP local). Se usa `performance.now()` porque es monótono; `Date.now()` no, porque lo corrige el NTP del sistema.

### 5.5 Predicción teórica (para contrastar, no es criterio)
- L₁ ≈ espera hasta el siguiente evento de conexión, U(0, CI), con CI negociado de 30–50 ms (lo da la línea L), más unos pocos ms de pila; cada retransmisión suma un CI. Mediana esperada: 15–30 ms.
- L₂ ≈ espera del tick de 200 ms, U(0, 200), más el WiFi. Mediana esperada: unos 100 ms. Saltos de +200 ms cuando un cliente no admite escritura.
- L_e2e: mediana de unos 120–130 ms y P99 del orden de 250–300 ms. Si se mide así, **el cuello no es el BLE sino el tick del Nodo**: es un resultado útil por sí mismo.

### 5.6 Instrumentación mínima
- **MCU** (bajo un flag de prueba): configurar el pin e invertirlo después de `k_sem_give(&g_ecg_packet_ready_sem)`.
- **Nodo** (bajo `#define TEST_BLE`): la ISR del GPIO (cola de marcas de tiempo); en `onFastTelemetry` registrar (t₁, mcu_seq); por serial, `F,<t_flanco_us>` y `R,<t1_us>,<seq>`; en el JSON, agregar `ecg_seqs:[…]` (el mcu_seq de cada paquete del lote); en `onWsEvent`, responder `p` con `P,<id>,<esp_timer_us>`.
- **Navegador** (solo con `?test=1`): pings cada 1 s; en `onmessage` registrar (performance.now(), ecg_seqs); un botón para descargar el CSV.

### 5.7 Protocolo (los 15 min de la sesión de §6)
Holter y Nodo a **1 m con línea de vista** (distancia nominal de uso), con el cable de sincronía y sin paciente. Navegador en el PC conectado al AP del Nodo, pestaña **en primer plano** (en segundo plano el navegador limita los temporizadores y sesga L₂) y ahorro de energía desactivado. Dashboard abierto, como en el uso real (con el histórico sincronizando). Se graba también el .BIN de esa sesión, para obtener N_breaks. Si se quiere un segundo punto, se repite a ~75 % del alcance máximo que midas tú; es opcional.

---

## 6. Plan de sesiones (versión 6: UNA sesión de 15 min, 3 fases de 5 min, 3 mediciones de presión; reemplaza las anteriores)

RAM y latencia de la SD se graban **en el .BIN** (evento 18 cada 10 s, build `CONFIG_HOLTER_TEST`). La latencia MCU→Nodo se mide **sin cable** (§7.3). El Holter funciona a batería, sin USB.

**Tres mediciones de presión: P1 en reposo, P2 en ejercicio y P3 en golpes.** El build de prueba usa el **modo de periodo fijo desde el inicio**, que ya existe (`synced = false` → slots en t0 + k·P; en este modo el periodo no tiene que dividir 60), con **P = 330 s (5,5 min)** y **sin reintentar lecturas inválidas** (un ciclo **omitido** por una falla pasajera, como una lectura de batería fallida, se reintenta **una vez a los 30 s**, dentro de la misma fase):
- la medición de arranque a los 60 s da **P1 (1:00)**;
- el slot k = 1 da **P2 (5:30)**: 30 s después de empezar el ejercicio, no en la transición;
- el slot k = 2 da **P3 (11:00)**;
- el slot k = 3 caería a las 16:30, después de terminada la sesión.

Cada ciclo dura unos 70–90 s (auto-cero 4 s, inflado ~12 s, desinflado de 170 a 40 mmHg a 3 mmHg/s ~45 s, vaciado). Aun con el **peor ciclo** (~150 s: inflado de 20 s + tope de desinflado de 120 s), cada medición termina dentro de su fase: P1 antes de 3:30, P2 antes de 8:00 y P3 antes de 13:30. Por eso la sesión **no se alarga** más allá de 15:00.

| Min (desde Iniciar) | Actividad | Presión | Ventanas de ECG (30 s) |
|---|---|---|---|
| 0–5 | **Reposo**, sentado | **P1** a 1:00 | 10 (~3 con presión) |
| 5–10 | **Ejercicio** a cadencia fija (metrónomo) | **P2** a 5:30, **sin dejar de ejercitar** | 10 (~3 con presión) |
| 10–15 | **Golpes** 1/s sobre los broches del pecho con la mano libre; se cambia de electrodo cada 1 min 40 s | **P3** a 11:00 | 10 (~3–4 con presión) |

**Detener a los 15:00** (P3 ya terminó, ver arriba). No se sueltan electrodos durante la sesión (la prueba de lead-off quedó fuera de esta versión).

Consecuencias que hay que declarar:
- **Todas las ventanas entran**: sin márgenes de transición y sin excluir los ciclos de presión. El SNR de cada fase es el del **uso real** (con presión incluida). Las primeras ventanas de cada fase pueden traer el cambio de frecuencia cardíaca (sobre todo al empezar el ejercicio): es un efecto real y queda dentro de la cifra. Los golpes empiezan con la FC todavía alta por el ejercicio.
- **Con y sin presión, sin botar datos:** cada ventana lleva la etiqueta `presion`. El informe da, por fase, la mediana de todas y, aparte, la de las ventanas sin presión y la de las ventanas con presión.
- **Una medición por condición = resultado por caso**, sin variabilidad entre ciclos. Por ciclo se informa e_r (sesgo de tasa) y σ_r (estabilidad dentro del ciclo, que sí tiene muchas muestras: la tasa local cada 200 ms durante unos 35 s ≈ 175 valores). No hay IC entre ciclos. Para generalizar se repite la sesión y se suman los ciclos por condición.
- **P2 en ejercicio:** el movimiento del brazo entra en la manga. Recomendación: **bicicleta estática, o trote suave con el brazo de la manga relajado y apoyado contra el torso**; el resto del cuerpo sigue en ejercicio. Es esperable que la estimación oscilométrica salga inválida. **P-A no depende de eso**: evalúa el lazo de desinflado. P-A usa todo ciclo que completó el desinflado; solo se excluye uno abortado (se informa el motivo).
- **Ruido de piso (P-B):** solo de **P1** (auto-cero en reposo). El auto-cero de P2 y P3 cae con movimiento o golpes y no es piso.
- **Sin la prueba de lead-off**, la latencia de la SD se mide en el régimen normal de escritura; no se fuerza ningún `fs_sync` por alarma crítica.
- **Apagado del Nodo** (ráfaga de reconexión): fuera de esta sesión, para no tener que excluir un tramo del PDR. El PDR y las latencias cubren los 15 min completos.
- **Cambio de la métrica de estabilidad de P-A** (se mantiene): σ_r = DE de la tasa local (regresión de 2 s, la misma del lazo) dentro de W, en mmHg/s. e_r = pendiente global − 3,0.

**Instrumentación del build de prueba** (`CONFIG_HOLTER_TEST`, separado de `diag`):
- Evento `SDF_EVT_TEST = 18` cada 10 s. **code 0 (SD):** L_SD máx (0,1 ms), L_SD media (0,1 ms) y tramas. **code 1 (RAM):** RAM ocupada (unidades de 16 B), heap máx (B) y la menor pila libre (B).
- RAM calculada en el equipo con `_image_ram_end − _image_ram_start` (§3.1).
- `t_enq` en `data_item_t` (§4.5).
- Planificador forzado a periodo fijo de 330 s; sin reintento de lecturas inválidas; un ciclo omitido se reintenta una vez a los 30 s (`HOLTER_TEST_NIBP_RETRY_DELAY_S`).
- `read_holter.py`: reconocer el evento 18.
- Nodo (`TEST_BLE`) y navegador (`?test=1`): como en §5.6, **sin** la ISR del GPIO.

## 7. Pipeline de procesamiento

### 7.1 Estructura (`MCU/python/validacion/`, Python 3 + numpy, scipy, matplotlib y neurokit2)

```
validacion/
  holter_bin.py   .BIN -> arrays numpy (reutiliza read_file() de read_holter.py: CRC, huecos, encabezado)
  sesion.py       t0 de la sesión, 3 bloques de 5 min sin márgenes, ventanas de 30 s con la etiqueta
                  de presión ([CYCLE_START, CYCLE_END]); ninguna se excluye
  ecg_snr.py      §1.3 -> ecg_snr.csv (ventana, t, M, SNR_dB, computable, motivo) + fig1
  presion.py      §2.3–2.4 -> presion_ciclos.csv (ciclo, r̂, e_r, RMS ε, σ_DC, σ_AC, estado) + fig2
  sistema.py      eventos 18 -> sistema.csv (t, RAM, L_SD máx/media) + fig3
  ble.py          log del Nodo + CSV del navegador + .BIN -> paquetes.csv (seq, t1, t2, L1, L2, Le2e) + fig5
  informe.py      corre todo -> resumen.md (UNA tabla con las cifras principales) + figuras PNG/PDF
  test_validacion.py   pruebas con datos sintéticos de resultado conocido (§7.4)
```

Uso: `python informe.py --bin SESION.BIN --nodo nodo.log --nav nav.csv --out resultados/` (sesión única, §6)

### 7.2 Gráficos (pensados para una presentación: un mensaje por panel)
0. **Cronograma** de la sesión (barra horizontal por bloques): es la leyenda común de todas las figuras.
1. **ECG:** un punto por ventana de 30 s (hueco si la ventana tuvo presión), una línea con la mediana del bloque y los ciclos de presión en gris (incluidos). Un solo cuadro con «mediana [P25–P75] (n), sin/con presión» por condición.
2. **Presión**, **tres paneles lado a lado (P1 reposo, P2 ejercicio, P3 golpes), con el mismo eje y el fondo del color de la condición.** Cada uno muestra la presión cruda (gris), la filtrada en W y la referencia de 3,0 mmHg/s punteada encima, con e_r y σ_r en la esquina. Se lee de un vistazo: si las curvas coinciden, sigue la referencia; un desvío de la línea punteada es sesgo; una ondulación es inestabilidad. En el título va el ruido de piso (P1).
3. **Sistema:** arriba, la RAM ocupada en escalera (pico acumulado) contra la reservada. Abajo, la L_SD máx por cada 10 s contra el criterio de 1,2 s y la holgura de 2,4 s, con el máximo global anotado.
4. **BLE:**
   - **Arriba, barras de paquetes perdidos por minuto** (de 300): una barra en 0 = bien. Cuadro con la entrega total e IC 95 %.
   - **Abajo, barras apiladas de la mediana por minuto:** el tramo BLE MCU→Nodo abajo y el Nodo→navegador encima (la altura total es la mediana e2e), más una marca con el P99 e2e. Muestra de un vistazo **dónde se va el tiempo**. Sin la nube de puntos.

Reglas de precisión: nunca suavizar un máximo. Cada figura dice su n, la ventana y la unidad. Las cifras de los cuadros salen del mismo CSV que el gráfico.

### 7.3 Latencia MCU→Nodo sin cable: envolvente inferior
El MCU arma los paquetes con el reloj del SAADC (TIMER3 con el cristal de alta frecuencia), así que sus instantes son t₀(k) = α + β·k (k = seq desenvuelto). El Nodo registra la llegada a(k) con `esp_timer`. Se resuelve el **programa lineal**: minimizar Σ(a(k) − α − β·k) sujeto a a(k) − α − β·k ≥ 0 para todo k (Moon, Skelly, Towsley, INFOCOM 1999). Eso estima de una vez la deriva entre relojes (β) y el desfase (α). Se hace por bloque de 10 min, por si la temperatura cambia la deriva.
- Resultado: L₁(k) = a(k) − α − β·k + L_mín, con L_mín ≥ 0 desconocido. Como el periodo de 200 ms no está enganchado al intervalo de conexión de 30–50 ms, algunos paquetes salen casi sin espera, y L_mín es solo el procesamiento más el aire (del orden de 1–3 ms).
- Se declara: «L₁ con un sesgo ≤ L_mín». Con la prueba opcional de 5 min con cable (§5.4) se mide L_mín y queda cerrado.
- Condición: sin `packet_break` dentro del bloque (se verifica con N_breaks del .BIN). Si hay uno, el bloque se parte ahí.

### 7.4 Pruebas del pipeline (antes de usar datos reales)
Cada script se valida contra señales sintéticas de resultado conocido. Las tolerancias son criterios de aceptación del software:
- **SNR:** latido de plantilla real (de `mcu_ecg_golden.bin`) más ruido gaussiano a SNR de 24, 18, 12, 6 y 0 dB, con HR de 60 y 150 lpm y variabilidad de RR. El estimado debe caer a **±0,5 dB**. Además, ventanas con 40 % de latidos ocultos deben quedar marcadas como no computables.
- **Presión:** rampa sintética (tasa 2,7/3,0/3,3) con oscilaciones de pulso, rizado de 10 Hz y ruido conocido, escrita como .BIN con `holter_bin` en modo escritura. Debe recuperar r̂ a **±0,01 mmHg/s** y σ_DC a ±5 %.
- **Sistema:** un .BIN con eventos 18 conocidos: lectura exacta y máximo global exacto.
- **BLE:** llegadas sintéticas con deriva de 40 ppm, desfase arbitrario, latencia U(0, 50) + 2 ms y 0,5 % de pérdidas. Debe recuperar las pérdidas **exactas** y L₁ a ±0,5 ms (+ L_mín).
- **Ida y vuelta del .BIN:** escribir y leer da arrays idénticos y CRC válido.

Todas corren con `python -m pytest validacion/`, igual que el resto de `tests/` del proyecto.

## 8. Implementación: archivos y forma de ejecutar

**Principio:** no es un firmware aparte ni una rama. Es el **mismo código** con instrumentación bajo un flag que **no deja código** en producción, igual que `diag` (`CONFIG_HOLTER_DIAG` + `diag.conf`). En el equipo no corre ningún test automático: el equipo corre el **build de prueba**, la persona ejecuta el protocolo de §6 y el análisis es offline. Los «tests» de código son pruebas en el PC de la instrumentación y del pipeline, y corren **antes** de flashear.

### 8.1 MCU (`MCU/`) — implementado
| Archivo | Cambio |
|---|---|
| `Kconfig` | `config HOLTER_TEST` (por defecto n) |
| **`holter_test.conf`** (nuevo) | Fragmento: `CONFIG_HOLTER_TEST=y` y lo que necesita la medición de RAM (`THREAD_MONITOR`, `THREAD_STACK_INFO`, `INIT_STACKS`, `SYS_HEAP_RUNTIME_STATS`). Se agrega como *Extra Kconfig fragment*, igual que `diag.conf` |
| **`test_instr_calc.h`** (nuevo) | Cálculos puros, probados en el PC: ventana de latencia (máx, media, n), fórmula de la RAM ocupada y codificación saturada en i16 |
| **`test_instr.h` / `test_instr.c`** (nuevos) | `test_instr_sd_frame(tipo, lat_cyc)` (hilo SD, spinlock). Un trabajo en la workqueue del sistema, cada 10 s, graba el evento 18 code 0 (SD) y code 1 (RAM: `_image_ram_end − _image_ram_start` − pila nunca usada de todos los hilos (`k_thread_foreach_unlocked`) − ISR − heap), más code 2 (marca) en cada tick de la sesión (redundante: una sola copia podía caer antes de que la SD aceptara eventos). Con el flag en n, el `.h` deja macros vacías |
| `CMakeLists.txt`, `main.c` | `test_instr.c` solo con `CONFIG_HOLTER_TEST`; `test_instr_init()` después de `diag_init()` |
| `storage_sd.c` | `#ifdef`: `t_enq` (`k_cycle_get_32()`, 30,5 µs) en `data_item_t`. Se mide desde el ítem que **completa** la trama (ECG de 250; presión llena, cerrada por desborde sin hueco o por la marca de fin) hasta que `frame_write` termina bien. Las parciales por hueco o por tiempo no se miden |
| `sd_format.h` | `SDF_EVT_TEST 18` y sus códigos `SDF_TEST_SD/RAM/MARKER` |
| `app_config.h` | `HOLTER_TEST_NIBP_PERIOD_S 330` |
| `nibp_control.c` | `#ifdef`: `sched_use_rtc()` = false (periodo fijo desde el inicio), periodo de 330 s y `SCHED_RETRIES_ENABLED 0` |
| `ui_oled.c` | `#ifdef`: «MODO PRUEBA» en la última fila; con una alarma, «ALM 0xNN PRB» |
| `diag.c` | Corregido `ram_static` (§3.1): `_image_ram_end − _image_ram_start` |
| `python/read_holter.py` | Describe el evento 18 |
| `tests/test_nibp_sched.c` | Periodo fijo de 330 s: mediciones a 60, 330 y 660 s exactos (y con sondeo irregular, a ≤ 1 s), ninguna más hasta 990 |
| **`tests/test_storage_sd_instr.c`** (nuevo, `make -C tests sdinstr`) | El hilo SD real con el flag encendido y reloj simulado: 200 ms al día, 1500 ms con el hilo atrasado, presión llena, por desborde y por fin de ciclo; ni las parciales ni los eventos se miden |
| **`tests/test_instr.c`** (nuevo, `make -C tests instr`) | Fórmula de la RAM, ventanas, redondeo y saturación |

### 8.2 Nodo (`Nodo/`): sin build aparte, se activa desde el dashboard
La instrumentación del Nodo no cambia nada clínico: no toca al Holter, solo registra y responde pings. Por eso va **siempre compilada** y se activa **en tiempo de ejecución**. Distinto es el caso del MCU: su build de prueba cambia el calendario de presión, así que se mantiene como build separado (seguridad).
- **Activación:** el primer `p,<id>` que llega por el WebSocket enciende el modo prueba. Si pasan 10 s sin pings, se apaga solo. Con el modo apagado: no hay líneas `R` por serial, el JSON no trae `ecg_seqs` y el comportamiento es idéntico al actual.
- Costo en flash: unos pocos KB (la aplicación usa ~88 % de su partición de 1,25 MB). Con el modo encendido: ~5 líneas por serial cada segundo y ~30 B más por mensaje.

| Archivo | Cambio |
|---|---|
| **`src/test_mode.h`** (nuevo) | Lógica pura, probada en el PC: `TestModeCtl` (se enciende con un ping y se apaga sola a los 10 s, también a través del desborde de `millis()`) y `test_parse_ping` |
| **`src/test_ble.h` / `.cpp`** (nuevos) | Cola de llegadas (64). El callback BLE solo encola (t_us, seq); `Task_WS_Broadcaster` imprime por serial `R,<esp_timer_us>,<mcu_seq>`, `#TEST,on/off` y `#TEST,lost,<n>`. Así el serial nunca demora la recepción BLE |
| `src/ble_client.cpp` | En `onFastTelemetry`, `test_ble_on_rx(mcuSeq)` como **primera línea** (si el modo está apagado, retorna de inmediato) |
| `src/telemetry_json.h/.cpp` | `EcgBatch` guarda el `mcu_seq` de cada paquete; con el modo encendido el JSON lleva `ecg_seqs:[…]` |
| `src/web_server.cpp` | En `onWsEvent`, un texto `p,<id>` → `test_ble_on_ping()` y respuesta inmediata |
| **`data/test_mode.js`** (nuevo) | Solo se carga con `?test=1`: ping cada 1 s, registro de (`performance.now()`, `ecg_seqs`) y botón «Descargar CSV de prueba» |
| `data/app.js` | Ganchos: carga `test_mode.js` **antes** de abrir el WebSocket si la URL trae `?test=1`; en `ws.onmessage` toma `performance.now()` antes de parsear y deriva los `P,...` al modo prueba. Además, **qué electrodo se soltó**: el ícono dice «Electrodo + suelto», «Electrodo − suelto» o «Electrodos + y − sueltos», y la alarma 0x10 lo agrega entre paréntesis, solo mientras `electrode` llega como número (dato vigente). Con `null` queda «Electrodos» |
| `test/host/test_nodo_host.cpp` | Con el modo apagado el JSON no cambia (comparado byte a byte con el actual). Con el modo encendido: `ecg_seqs` exactos con huecos y lotes de 8, y que se apague solo a los 10 s |
| `test/test_dashboard.js` | Caso `?test=1` en jsdom: ping/pong simulado, CSV correcto y el dashboard sin cambios respecto del modo normal |

### 8.3 Pipeline (`MCU/python/validacion/`) — implementado
`holter_bin.py` (lector y escritor del .BIN; **rechaza** un .BIN sin el evento 18 code 2), `sesion.py` (cronograma y ventanas: **cambiar aquí si cambia el protocolo**), `ecg_snr.py` (detector de Pan-Tompkins con reaprendizaje y umbral mínimo de 2 pasadas, y SNR), `presion.py`, `sistema.py`, `ble.py`, `graficos.py`, `informe.py`, `sintetico.py` (sesión sintética de resultados conocidos) y `test_validacion.py` (31 pruebas). Las figuras se llaman `0_cronograma`, `1_ecg_snr`, `2_presion`, `3_sistema` y `4_ble`. Uso en `README.md` de la carpeta.

Supuesto declarado del eje de tiempo BLE: el primer paquete recibido es el del inicio de la sesión (t = 0), y cada paquete dura 200 ms.

### 8.4 Cómo se ejecuta
**Una vez:** dos configuraciones de build del MCU, cada una en su carpeta:
- `build` (normal): `-DEXTRA_CONF_FILE=promicro_nrf52840_uf2.conf`
- `build_test` (prueba): `-DEXTRA_CONF_FILE="promicro_nrf52840_uf2.conf;holter_test.conf"`

En la extensión nRF Connect de VS Code son dos *Build Configurations*. Cada una conserva su `zephyr.uf2`: pasar de una a otra es **solo flashear**, sin tocar fragmentos ni recompilar (salvo que cambie el código). El Nodo se actualiza **una sola vez** con el firmware nuevo (`pio run -t upload` y `pio run -t uploadfs`), que sirve para el uso normal y para la prueba.

**Cada prueba:**
1. Tests en el PC: `make -C MCU/tests`, `sh Nodo/test/run_tests.sh` y `python -m pytest MCU/python/validacion`. Además, el ensayo general: `make -C MCU/tests sim` simula los 15 min con el código real de la SD y del planificador, el `test_mode.js` real del navegador y el análisis real, y compara cada cifra con lo inyectado (debe terminar en «SIMULACIÓN: TODO OK»).
2. Flashear en el MCU el `zephyr.uf2` de `build_test`. En Reposo el OLED está apagado (sin VCC): al **Iniciar** debe decir «MODO PRUEBA / iniciado» (con el build normal dice «Monitoreo iniciado»).
3. Serial del Nodo grabado con `python MCU/python/log_serial.py COMx --out logs`, **antes** de abrir el dashboard (abrir el puerto puede reiniciar el ESP32). Navegador en `http://<ip del Nodo>/?test=1`, pestaña en primer plano. El logger guarda solo cada monitoreo en `logs/sesion_*.log` (marcas `#SES,start/stop` del Nodo), sin marcadores manuales.
4. Seguir el cronograma de §6; detener a los 15:00; descargar el CSV; sacar el .BIN.
5. `python MCU/python/validacion/informe.py --bin S.BIN --nodo logs/sesion_<fecha>_<hora>_s<id>.log --nav nav.csv --out resultados/`
6. **Volver a lo normal:** flashear en el MCU el `zephyr.uf2` de `build`. En el Nodo no hay que hacer nada: se abre el dashboard sin `?test=1` y el modo prueba se apaga solo a los 10 s.

Cómo comprobar que producción no cambió: compilar el build de producción antes y después del cambio. Debe dar el **mismo tamaño de flash y de RAM** en el resumen del enlazador, y `zephyr.map` no debe tener símbolos `test_instr`.

### 8.5 Verificación de la implementación (28-10-2026)
- **Firmware del MCU compilado de verdad** con nRF Connect SDK v3.4.1 y Zephyr SDK 1.0.1 (`promicro_nrf52840/nrf52840/uf2`, los mismos overlays y fragmentos), sin warnings:

  | Build | Flash | RAM |
  |---|---|---|
  | Original (antes de los cambios) | 347 564 B | 122 388 B |
  | **Producción con los cambios** | **347 564 B** | **122 388 B** — `zephyr.bin` **idéntico byte a byte** al original (mismo SHA-256) y sin símbolos `test_instr` |
  | Build de prueba (`holter_test.conf`) | 349 008 B (+1 444) | 122 620 B (+232) |
  | Prueba + `diag.conf` | 361 892 B | 147 292 B |
- **Nodo:** los 9 `.cpp` compilan con el toolchain real del ESP32 (xtensa esp-2021r2-patch5, Arduino-ESP32 2.0.17, NimBLE 1.4.3, AsyncTCP/ESPAsyncWebServer-esphome, ArduinoJson 7.4.3). No se enlazó (el registro de PlatformIO no era accesible desde el entorno de trabajo).
- **Pruebas en el PC, todas en verde:** `make -C MCU/tests` (incluye `sdinstr` e `instr`), `sh Nodo/test/run_tests.sh` (host con el modo prueba, dashboard con el electrodo y `?test=1`) y `pytest MCU/python/validacion` (28 pruebas: SNR a ±0,5 dB de 24 a 6 dB con 60 y 150 lpm, detector contra los latidos verdaderos del fixture golden, tasa de desinflado a ±0,01 mmHg/s, pérdidas BLE exactas cruzando la vuelta del contador, L1 a ±0,5 ms y L2 a ±2 ms con 40 ppm de deriva).
- **Pendiente: en hardware.** Correr una sesión real corta (5 min) para confirmar el rótulo del OLED, los eventos 18 en el .BIN y las líneas `R` del Nodo antes de la sesión de 15 min.

## Referencias
- Iravanian S., Tung L. *A novel algorithm for cardiac biosignal filtering based on filtered residue method.* IEEE Trans. Biomed. Eng., 2002.
- Aldecoa Sánchez del Río B., Lopetegi T., Romero I. *Assessment of Different Methods to Estimate Electrocardiogram Signal Quality.* Computing in Cardiology 38:609–612, 2011. https://www.cinc.org/archives/2011/pdf/0609.pdf
- Moody G. B., Muldrow W. K., Mark R. G. *A noise stress test for arrhythmia detectors.* Computers in Cardiology, 1984. Definición de SNR de `nst`: https://physionet.org/content/wfdb/10.6.2/doc/wag-src/nst.1
- *ECG signal quality in intermittent long-term dry electrode recordings with controlled motion artifacts.* Sci. Rep., 2024. https://www.nature.com/articles/s41598-024-56595-0
- Cristian F. *Probabilistic clock synchronization.* Distributed Computing 3, 1989. Mills D. et al., RFC 5905 (NTPv4).
- IEC 80601-2-30 (esfigmomanómetros automáticos no invasivos), exactitud de la presión en la manga.
- Script de enlace de Zephyr para Cortex-M (`__kernel_ram_start`, `__kernel_ram_end`): https://github.com/zephyrproject-rtos/zephyr/blob/main/include/zephyr/arch/arm/cortex_m/scripts/linker.ld
