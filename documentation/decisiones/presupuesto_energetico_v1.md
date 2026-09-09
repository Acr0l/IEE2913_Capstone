# Presupuesto energético del Holter — estimación v1 (PWR-7)

**Autor:** estimación asistida, base para validación experimental
**Fecha:** 2026-09-08
**Estado:** ESTIMACIÓN PRE-MEDICIÓN. Ningún número de este documento sustituye la campaña INA219 descrita en `03_soluciones.tex` (Metodología de caracterización del consumo).
**Fuentes:** `hardware/kicad/holter/holter.kicad_sch`, `Informe_2/sections/{02_problema,03_soluciones}.tex`, `documentation/datasheets/{ad8232,MPS20N0040D-S}.pdf`, acta 23/08/2026.

---

## 0. Veredicto en una línea

**La autonomía de 24 h no es el requisito que aprieta.** Con el pack 2S propuesto, el margen es de **6 a 9 veces** en el escenario nominal y **nunca baja de 2.4×** salvo que las celdas 18650 sean falsificadas. El riesgo real de PWR-7 no es la energía: es (a) la **veracidad de la etiqueta "4800 mAh"** y (b) el **pico de corriente de arranque de la bomba contra el límite de 2 A del TPS63070**, que ya está identificado y diferido.

Corolario incómodo: **el pack está sobredimensionado entre 5× y 9×**, y eso choca de frente con el requisito no funcional de **peso < 300 g**.

---

## 1. Supuestos (léelos antes que las tablas)

Todo número aquí abajo es un supuesto mío, no un dato del proyecto. Si uno de estos cambia, cambia el resultado.

### 1.1 Supuestos de perfil de operación

| # | Supuesto | Origen | Impacto si es falso |
|---|---|---|---|
| A1 | 40 mediciones NIBP/día (32 diurnas c/30 min + 8 nocturnas c/60 min) | `03_soluciones.tex`, explícito | Lineal sobre bomba+válvula (~55% del total) |
| A2 | Ciclo NIBP completo ≈ 90 s (15 s inflado + ~70 s desinflado + settle) | **Derivado, contradice el informe** — ver §7.1 | Lineal sobre válvula |
| A3 | Inflado hasta ~180 mmHg (techo adaptativo, no 300 mmHg) | Decisión previa (techo = PAS + margen) | Inflar a 300 mmHg ≈ +70% energía de bomba |
| A4 | ECG + IMU muestrean 250 Hz **las 24 h sin interrupción** | ECG-3, `03_soluciones.tex` | Es el piso irreducible del consumo |
| A5 | BLE transmite `Fast_Telemetry` 5 Hz × 50 muestras **de forma continua** | Char 2 del GATT | Ver §7.2: esto contradice "BLE solo ocasional" |
| A6 | OLED se enciende ~20 veces/día × 10 s | Supuesto mío, no está en el informe | Irrelevante (0.4% del total) |
| A7 | LEDs de estado/grabación **parpadean** (~2% duty), no quedan fijos | Supuesto mío | **Crítico**: fijos serían +6 mA, ~40% del dominio digital |
| A8 | La microSD se escribe en bloques agregados de 4 kB, no sector a sector | Supuesto mío | Sector a sector ≈ +2-3× energía de SD |

### 1.2 Supuestos de componentes no cerrados en el diseño

| # | Supuesto | Comentario |
|---|---|---|
| B1 | Bomba: 500 mA @ 6 V nominal (rango 300–800 mA) | **No hay bomba seleccionada en el repo.** Es el mayor hueco de datos junto con la válvula. |
| B2 | Válvula solenoide: 250 mA @ 6 V (rango 150–400 mA) | Ídem. Sin parte comprometida. |
| B3 | IMU: 1.5 mA @ 250 Hz 6 ejes (rango 0.55–4.0 mA) | **No hay IMU seleccionada.** Un MPU-6050 son ~3.9 mA; un LSM6DSO ~0.55 mA. Factor 7×. |
| B4 | microSD: 8 mA promedio a 3.5 kB/s (rango 3–25 mA) | La incertidumbre más grande del dominio digital. Depende de la tarjeta, no del diseño. |
| B5 | Puente de presión: 0.66 mA (3.3 V / 5 kΩ) | Datasheet MPS20N0040D: Rpuente 4–6 kΩ, "5 VDC o corriente constante 1 mA". Con polarización de 100 µA (TIDA-010266) bajaría a 0.1 mA. |
| B6 | DevBoard SuperMini: LDO propio + **sin** LED de power permanente | Si trae LED de power soldado (varias variantes lo traen), son +3 mA gratis las 24 h. **Verificar físicamente.** |

### 1.3 Supuestos de eficiencia de conversión

| Etapa | Nominal | Rango | Nota |
|---|---|---|---|
| Buck 7.4 V → 3.7 V a ~15 mA | 78% | 65–88% | A carga muy liviana un buck cae bastante; este es un supuesto blando |
| LDO 3.7 → 3.3 V (MCP1700 / LDO devboard) | 89% | 85–92% | Es solo la razón de tensiones; Iq del MCP1700 es 1.6 µA, despreciable |
| **Cadena digital total** | **69.4%** | 55–81% | Por cada 100 mW en el riel de 3.3 V se sacan ~144 mW de la batería |
| TPS63070 7.4 V → 6 V a 0.5–1 A | 90% | 85–93% | Buena carga para él, opera cerca del óptimo |

---

## 2. Consumo por bloque — dominio digital 3.3 VD (continuo, 24 h)

Este dominio nunca se apaga mientras dura el estudio.

| Bloque | I nom (mA) | I min | I max | Confianza | Base |
|---|---|---|---|---|---|
| nRF52840 core + SAADC/PPI/EasyDMA (adquisición 250 Hz, CPU dormida entre buffers) | 3.0 | 1.8 | 5.5 | **Probable** | Cortex-M4F 64 MHz ~3.7 mA activo con DC/DC; duty de CPU bajo por EasyDMA, pero HFCLK y periféricos quedan activos |
| Radio BLE (5 Hz × 100 B + 1 Hz slow) | 0.8 | 0.3 | 2.0 | **Especulativo** | Depende del connection interval negociado, no fijado aún |
| microSD (3.5 kB/s continuos) | 8.0 | 3.0 | 25.0 | **Especulativo** | Es específico de la tarjeta. Ver §6 |
| IMU 6 ejes @ 250 Hz | 1.5 | 0.55 | 4.0 | **Especulativo** | Sin parte elegida (B3) |
| RTC DS3231 | 0.15 | 0.11 | 0.65 | **Alta** | 110 µA typ timekeeping, hasta 650 µA con I2C activo |
| AD8232 + RLD + red de electrodos | 0.25 | 0.17 | 0.40 | **Alta (datasheet)** | "Low supply current: 170 µA (typical)", `ad8232.pdf` línea 6 |
| OLED SSD1306 (promedio, A6) | 0.05 | 0.01 | 0.30 | Probable | ~15 mA encendido × 0.23% duty |
| LEDs D3/D4, 220 Ω @ 3.3 V (A7, parpadeo 2%) | 0.25 | 0.05 | **6.0** | **Especulativo** | 220 Ω → **5.9 mA por LED encendido**. Ver §7.3 |
| Pull-ups/pull-downs de los 5 high-side switches (R 100 k) | 0.20 | 0.05 | 0.50 | Probable | ~84 µA por switch activo desde VBAT |
| Buzzer (solo en falla) | ~0 | 0 | 0.1 | Alta | Evento excepcional |
| **Subtotal 3.3 VD** | **14.2** | **8.0** | **28.0** | | |

**Energía diaria del dominio digital:** 14.2 mA × 3.3 V = 46.9 mW en el riel → **67.4 mW desde batería** → **1.62 Wh/día**.

---

## 3. Consumo por bloque — dominio analógico 3.3 VA (conmutado)

Encendido por el high-side switch solo durante el ciclo NIBP: 90 s × 40 = **1 hora/día (4.2% duty)**.

| Bloque | I (mA) encendido | Confianza | Nota |
|---|---|---|---|
| Puente resistivo del sensor de presión | 0.66 | Alta (datasheet) | Rpuente 4–6 kΩ; con polarización de 100 µA CC baja a 0.1 mA |
| MCP6002 (U2, dual, ruta DC) | 0.20 | Alta (datasheet) | ~100 µA/amplificador |
| Segunda etapa ruta AC (INA/opamp **no presente en el esquemático**) | 0.30 | Especulativo | Ver §7.4 |
| Divisor de batería 270k+20k, conmutado | 0.03 | Alta | 8.4 V / 290 kΩ = 29 µA, y solo durante la lectura |
| **Subtotal 3.3 VA (encendido)** | **1.19** | | |

**Energía diaria:** 1.19 mA × 3.3 V × 1 h / 0.694 = **0.006 Wh/día**.

> **Este bloque es energéticamente irrelevante.** El MOSFET high-side que lo conmuta se justifica por aislamiento de ruido y por seguridad, **no** por ahorro de energía: ahorra ~0.13 Wh/día sobre un total de 3.6 Wh. Vale la pena decirlo en el informe con honestidad en vez de venderlo como medida de autonomía.

---

## 4. Consumo por bloque — riel de 6 V, actuadores (conmutado)

| Bloque | I @ 6 V | t por ciclo | ciclos/día | Energía/día (con η=90%) | Confianza |
|---|---|---|---|---|---|
| Bomba (inflado) | 500 mA | 15 s | 40 | **0.556 Wh** | Especulativo (B1) |
| Válvula solenoide (energizada todo el ciclo) | 250 mA | 75 s | 40 | **1.389 Wh** | Especulativo (B2) |
| TPS63070 Iq durante on-time | ~50 µA | 90 s | 40 | <0.001 Wh | Alta |
| **Subtotal actuadores** | | | | **1.945 Wh/día** | |

### El hallazgo importante de esta sección

**La válvula consume 2.5× más que la bomba.** No es intuitivo y es consecuencia directa de la topología elegida: la válvula que sella el circuito neumático **debe estar energizada durante todo el ciclo** (inflado + los ~70 s de desinflado a 2–3 mmHg/s), mientras que la bomba solo trabaja 15 s.

Mitigación de bajo costo: **reducir la corriente de sostenimiento (hold) de la válvula por PWM**. Un solenoide necesita corriente completa solo para el *pull-in* (~20–50 ms); después sostiene con 30–50% de la corriente. Como ya se planifica PWM sobre la válvula para modular el desinflado, aplicar PWM de sostenimiento también durante el inflado es prácticamente gratis en firmware y **recorta ~0.6–0.9 Wh/día (≈20% del total del sistema)**.

---

## 5. Totales y escenarios

| Escenario | Digital | Analógico | Bomba | Válvula | **Total** | P media | I media @7.4 V |
|---|---|---|---|---|---|---|---|
| Optimista | 0.78 Wh | 0.003 Wh | 0.22 Wh | 0.65 Wh | **1.65 Wh/día** | 69 mW | 9.3 mA |
| **Nominal** | **1.62 Wh** | **0.006 Wh** | **0.56 Wh** | **1.39 Wh** | **3.57 Wh/día** | **149 mW** | **20.1 mA** |
| Pesimista | 4.01 Wh | 0.017 Wh | 1.57 Wh | 3.29 Wh | **8.89 Wh/día** | 371 mW | 50.1 mA |

**Reparto nominal:** válvula 39% · digital 45% (de la cual microSD ~26 pts, MCU ~10 pts, IMU ~5 pts) · bomba 16% · analógico 0.2%.

### Varianza

| Métrica | Valor |
|---|---|
| Rango total | 1.65 – 8.89 Wh/día |
| **Varianza respecto al nominal** | **−54% / +149%** |
| Factor pesimista/optimista | 5.4× |
| Confianza global de la estimación | **Media-baja**. La estimación sirve para decidir arquitectura, no para dimensionar al límite. |

**Contribución a la varianza (de mayor a menor):**

1. **Corriente de la válvula y duración del ciclo** (~35% de la varianza) — no hay parte seleccionada y el tiempo de ciclo está en disputa (§7.1)
2. **microSD** (~25%) — rango 3–25 mA, y no es una variable de diseño sino de la tarjeta comprada
3. **Corriente de la bomba** (~15%) — sin parte seleccionada
4. **IMU** (~10%) — sin parte seleccionada, factor 7× entre alternativas razonables
5. **LEDs / eficiencia del buck a carga liviana** (~15%)

---

## 6. Autonomía: dónde está el riesgo real

Se descarga hasta el umbral de firmware de 6 V de pack (3.0 V/celda, PWR-6), lo que aprovecha ~90% de la capacidad nominal.

| Pack | Wh nominal | Wh útil | Autonomía opt. | **Autonomía nom.** | Autonomía pes. |
|---|---|---|---|---|---|
| 2S "4800 mAh" según etiqueta | 35.5 | 32.0 | 19.4 d | **9.0 d** | 3.6 d |
| 2S celdas reales de marca (3.0–3.5 Ah) | 24.1 | 21.6 | 13.2 d | **6.1 d** | 2.4 d |
| 2S celdas AliExpress reales ~2.0 Ah | 14.8 | 13.3 | 8.1 d | **3.7 d** | 1.5 d |
| 2S celdas AliExpress malas ~1.2 Ah | 8.9 | 8.0 | 4.9 d | **2.2 d** | **0.9 d ← falla** |

### El supuesto que hay que atacar

**No existen celdas 18650 de 4800 mAh.** El récord de la industria en formato 18650 (Panasonic/Samsung/LG/Molicel) está en torno a **3500 mAh**; las celdas etiquetadas 4800–9900 mAh son sistemáticamente falsificadas y entregan típicamente **1000–2200 mAh reales**. Esto no es una objeción menor: es la diferencia entre 9 días de autonomía y 22 horas.

**Acción concreta:** medir la capacidad real del pack con una descarga a corriente constante (0.2 C, de 4.2 a 3.0 V/celda) **antes** de citar cualquier cifra de autonomía en el informe. Es un ensayo de 5 horas con carga resistiva y el INA219 que ya está en el plan, y convierte el único número verdaderamente frágil del presupuesto en un dato medido.

**Aun así, el requisito se cumple:** solo la combinación de celdas falsificadas *y* escenario pesimista simultáneos baja de 24 h. En el resto del espacio de casos hay margen de 2.2× a 19×.

### La consecuencia incómoda del sobredimensionamiento

Con celdas reales de marca hay margen de **6×** sobre las 24 h exigidas. Dos 18650 pesan ~90–100 g más portacélulas, BMS y cargador: del orden de **120 g de los 300 g** del presupuesto de peso, contra un requisito que además debe alojar manga, bomba, válvula y tubos.

Alternativas si el peso aprieta (el TPS63070 acepta 2–16 V de entrada, así que **1S también genera los 6 V**):

- **1S 18650 (≈47 g):** ~2.5–3 días de autonomía nominal. Ahorra ~50 g. Obliga a cambiar cargador (el IP2326 es 2S/3S) y BMS. Costo de rediseño: medio.
- **1S LiPo 2000 mAh (≈40 g):** ~2 días. Mismo cambio de cargador.
- **Mantener 2S:** cero rediseño, margen enorme, ~50–60 g de penalización.

Mi lectura: **mantener 2S para la primera iteración** (el rediseño de la cadena de carga a estas alturas del semestre no vale 50 g) pero **decirlo explícitamente en el informe como decisión consciente**, con el margen calculado. Un pack sobredimensionado justificado se lee como criterio; uno sin justificar se lee como falta de presupuesto energético.

---

## 7. Inconsistencias detectadas al construir el presupuesto

### 7.1 El ciclo NIBP de "60 s" no cierra con el desinflado de 2–3 mmHg/s

`03_soluciones.tex` (Almacenamiento Local) asume "un máximo conservador de 60 segundos por cada ciclo de inflado/desinflado". Pero PRS-4 exige desinflado de **2–3 mmHg/s**: bajar de 180 a 40 mmHg toma **47–70 s solo de desinflado**, más 10–20 s de inflado. El ciclo real es **60–90 s**, no 60 s como máximo.

Impacto: subestima el tiempo de energización de la válvula en ~50%, es decir ~0.5 Wh/día. También subestima el tamaño del archivo de presión (irrelevante: 240 kB sobre 310 MB). **Corregir la cifra en el informe** — es un número fácil de cuestionar en la defensa.

### 7.2 `Fast_Telemetry` a 5 Hz × 50 muestras contradice el argumento de "BLE ocasional"

`02_problema.tex` dice que el diseño "exige... la minimización del ciclo de trabajo de las transmisiones por Bluetooth", y la sección del nodo cuidador dice que BLE se usa "principalmente para transmitir información de estado de manera ocasional". Pero Char 2 del GATT transmite **5 Hz × 50 muestras de ECG = el stream completo de 250 Hz, 500 B/s, las 24 h**. Eso es streaming continuo, no telemetría ocasional.

Energéticamente **no es grave** (~0.8 mA, ~6% del total). Argumentalmente **sí lo es**: son dos afirmaciones del mismo informe que se contradicen y es exactamente el tipo de cosa que se pregunta en una revisión. Hay dos salidas: (a) reconocer que el ECG se transmite continuo y justificarlo con el número de consumo real (que es bajo), o (b) bajar `Fast_Telemetry` a ráfagas bajo demanda desde el nodo.

### 7.3 Las resistencias de 220 Ω de los LEDs son el consumo más grande que nadie está mirando

R11 y R21 = 220 Ω. Con Vf ≈ 2.0 V sobre 3.3 V: **5.9 mA por LED encendido**. Un "LED de grabación" encendido de forma fija durante las 24 h consume **más que el MCU, el AD8232, el RTC y la IMU sumados**, y aporta ~1.4 Wh/día — el 40% de todo el presupuesto.

Acciones: (a) el LED de grabación debe **parpadear** (p. ej. 20 ms cada 2 s → 1% duty), (b) subir las resistencias a 1–2.2 kΩ (un LED moderno es perfectamente visible a 1–2 mA), (c) **verificar si la DevBoard SuperMini trae LED de power soldado** y, si lo trae, desoldarlo.

### 7.4 El esquemático tiene un solo MCP6002 donde el informe describe dos rutas INA

`03_soluciones.tex` describe rutas DC y AC, cada una basada en un amplificador de instrumentación, con la AC en filtro pasa-banda de dos etapas y ~30 dB adicionales. El esquemático tiene **un** MCP6002 (dos opamps) y ningún INA. O el diseño analógico está incompleto, o se está apoyando en el acondicionamiento interno del XGZP6847A — pero el esquemático instancia el **MPS20N0040D** (puente crudo). Energéticamente da igual (décimas de mA sobre 4.2% de duty); de coherencia documental, no.

### 7.5 Terminología NO/NC de la válvula

El informe dice "válvula normalmente cerrada (NC) hacia la atmósfera: solo sella el circuito neumático y permite el inflado mientras está energizada". El comportamiento descrito (des-energizada → venteo) es el de una válvula **normalmente abierta hacia la atmósfera**, que además es lo que decía la decisión original. La conducta fail-safe es la correcta y es la que da el layer de seguridad intrínseco; la etiqueta "NC" es la que está mal usada y contradice el registro de decisiones previo. Vale la pena unificar el término antes de la entrega.

### 7.6 El INA219 no puede medir el piso de consumo

La metodología de PWR-7 propone caracterizar con un INA219. Con el shunt estándar de 0.1 Ω, la resolución de corriente del INA219 es del orden de **100 µA/LSB**. Sirve perfectamente para la bomba, la válvula y el riel de 6 V, pero **no resuelve** las corrientes de reposo del MCU (µA) ni distingue 0.15 mA del DS3231 de 0.25 mA del AD8232.

Recomendación: **dos puntos de medición con dos shunts distintos** — 0.01–0.05 Ω en el riel de 6 V (actuadores, hasta 2 A) y 1–2 Ω en el riel de 3.3 V digital (mA y sub-mA). O, si hay acceso, un Nordic PPK2 para el dominio digital, que cubre nA a 1 A y está diseñado exactamente para esto.

---

## 8. Lo que sí es el cuello de botella: corriente de pico

La energía sobra; la corriente instantánea no necesariamente.

| Condición | I entrada al TPS63070 |
|---|---|
| Bomba 500 mA @ 6 V, VBAT = 8.4 V | 0.40 A |
| Bomba 500 mA @ 6 V, VBAT = 7.4 V | 0.45 A |
| Bomba 500 mA @ 6 V, **VBAT = 4.8 V (piso del BMS)** | **0.69 A** |
| Bomba + válvula 750 mA, VBAT = 4.8 V | **1.04 A** |
| **Inrush de arranque de bomba (4× estimado), VBAT = 4.8 V** | **2.78 A** ← **excede el límite de 2 A del TPS63070** |

El motor de la bomba arranca con corriente de rotor bloqueado de 3–6× la nominal durante 10–50 ms. A batería baja, en modo boost, esto puede pegarle al límite de corriente del TPS63070 y provocar un hiccup o un colapso del riel de 6 V justo en el instante en que arranca una medición. Este riesgo **ya estaba identificado y diferido conscientemente**; el presupuesto energético no lo cambia, pero sí confirma que es el único punto donde el bloque de energía puede fallar de verdad.

Mitigaciones baratas, en orden de esfuerzo: **arranque suave por PWM de la bomba** (rampa de duty en 100–200 ms, cero costo en hardware) > **condensador de bulk en la salida de 6 V** (el C4 de 1000 µF del esquemático puede estar ya cumpliendo esta función — verificar en qué nodo está) > sustituir el convertidor.

---

## 9. Plan de medición para cerrar la varianza

Ordenado por reducción de incertidumbre por hora de trabajo:

| # | Ensayo | Cierra | Esfuerzo | Reduce varianza |
|---|---|---|---|---|
| 1 | Descarga a 0.2 C del pack, 4.2 → 3.0 V/celda | Capacidad real de las celdas | 5 h desatendidas | **Elimina el único riesgo de incumplimiento** |
| 2 | Corriente de bomba y válvula a 6 V, con osciloscopio en el arranque | B1, B2 e inrush | 1 h | ~50% de la varianza total |
| 3 | Corriente media del riel 3.3 VD con firmware en adquisición continua | microSD + MCU + IMU juntos | 2 h (requiere firmware) | ~35% de la varianza |
| 4 | Perfil de un ciclo NIBP completo, sincronizado con el marcador GPIO de la máquina de estados | A2 y el reparto real bomba/válvula | 1 h | Confirma §7.1 |
| 5 | Corriente en reposo con todo apagado salvo MCU en sleep | Piso del sistema | 30 min | Baja, pero es el número que se cita en defensa |

El marcador GPIO de transiciones de estado que ya está en la metodología es la pieza clave del ensayo 4: sin él, el registro del INA219 es una curva sin atribución a bloques.

---

## 10. Tabla resumen para el informe

| Bloque | Consumo | Duty | Energía/día | Confianza |
|---|---|---|---|---|
| MCU nRF52840 (adquisición + procesamiento online) | 3.0 mA @ 3.3 V | 100% | 0.34 Wh | Probable |
| Comunicación BLE | 0.8 mA @ 3.3 V | 100% | 0.09 Wh | Especulativo |
| Almacenamiento microSD | 8.0 mA @ 3.3 V | 100% | 0.91 Wh | Especulativo |
| IMU 6 ejes | 1.5 mA @ 3.3 V | 100% | 0.17 Wh | Especulativo |
| Front-end ECG (AD8232) | 0.25 mA @ 3.3 V | 100% | 0.03 Wh | Alta (datasheet) |
| RTC DS3231 | 0.15 mA @ 3.3 V | 100% | 0.02 Wh | Alta |
| Interfaz (OLED + LEDs + buzzer) | 0.30 mA equiv. | <1% | 0.03 Wh | Especulativo |
| Switches y polarizaciones | 0.20 mA | 100% | 0.02 Wh | Probable |
| Sensor y acondicionamiento de presión | 1.19 mA @ 3.3 V | 4.2% | 0.006 Wh | Alta |
| **Bomba** | 500 mA @ 6 V | 0.7% | **0.56 Wh** | Especulativo |
| **Válvula solenoide** | 250 mA @ 6 V | 3.5% | **1.39 Wh** | Especulativo |
| **TOTAL** | | | **3.57 Wh/día** (149 mW, 20 mA @ 7.4 V) | −54% / +149% |

**Autonomía nominal con celdas reales de marca: ~6 días. Requisito: 1 día. Margen: 6×.**
