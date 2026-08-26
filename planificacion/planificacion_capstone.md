# Planificación IEE2913 — Capstone

**Ventana:** 24-08-2026 → 30-11-2026 · **Sprints de 2 semanas**

| Sprint | Inicio | Término |
|---|---|---|
| S1 | 2026-08-24 | 2026-09-06 |
| S2 | 2026-09-07 | 2026-09-20 |
| S3 | 2026-09-21 | 2026-10-04 |
| S4 | 2026-10-05 | 2026-10-18 |
| S5 | 2026-10-19 | 2026-11-01 |
| S6 | 2026-11-02 | 2026-11-15 |
| S7 | 2026-11-16 | 2026-11-30 |

## Responsables por bloque

| Bloque | Responsable |
|---|---|
| ECG + protecciones | Seba |
| Presión + protecciones | Landeta |
| MCU + control | Germán |
| Alimentación + protecciones | Landeta |
| Interfaz | Seba |
| Nodo cuidador | Germán |


## Diseño

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S1 | Diseño de alto nivel | Germán (líder) + Seba + Landeta | 2026-08-24 | 2026-08-31 | Definir requisitos del sistema, diagrama de bloques, interfaces entre bloques (señales, niveles, protocolos), presupuesto de energía y criterios de aceptación. Documentar supuestos y restricciones. |
| S2 | Diseño de medio nivel | Cada dueño de bloque | 2026-09-01 | 2026-09-12 | Por bloque: elegir topología y familia de componentes (amplificadores, sensores, convertidores, MCU), cálculos de ganancia, ancho de banda, filtros, potencia y márgenes. Definir esquema de protecciones de cada bloque. |

## Hito

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S2 | HITO: fin etapa de diseño conceptual | Equipo | 2026-09-12 | 2026-09-12 | Revisión cruzada entre los tres integrantes: coherencia de interfaces, presupuesto de energía cerrado y BOM preliminar aprobado antes de bajar a esquemáticos. |

## Diseño

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S2-S3 | Diseño de bajo nivel | Cada dueño de bloque | 2026-09-14 | 2026-09-25 | Esquemáticos definitivos con part numbers reales, valores exactos, tolerancias, cálculos de peor caso, footprints y notas de layout (retornos, planos, separación analógico/digital). |

## Prototipo 1

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S3 | Compra de componentes | Landeta | 2026-09-21 | 2026-10-02 | Consolidar BOM, cotizar, verificar stock y alternativas 2nd-source, emitir orden. Considerar plazos de importación y aduana como riesgo principal de la carta Gantt. |
| S3 | Diseñar primera caja en 3D | Seba | 2026-09-21 | 2026-10-02 | Modelo CAD con holguras generosas: acceso a conectores, ventilación, montaje de PCB, paso de mangueras de presión y electrodos. Prioridad: facilidad de debug, no estética. |
| S3 | Diseño 1ra PCB (bloques separados y fáciles de debuguear) | Cada dueño de bloque | 2026-09-22 | 2026-10-03 | Layout con cada bloque en su propia zona, test points, jumpers/0 ohm para aislar etapas, headers de medición y serigrafía clara. Revisión DRC y checklist de fabricación. |
| S4 | Fabricar primera caja | Seba | 2026-10-05 | 2026-10-09 | Impresión 3D, post-proceso, insertos y verificación dimensional contra el modelo. |
| S4 | Mandar a hacer 1ra PCB | Germán | 2026-10-06 | 2026-10-16 | Generar gerbers, BOM y pick&place; enviar a fabricación. Bloquear ~10 días hábiles entre envío y recepción. |
| S4 | Testear primera caja | Seba | 2026-10-12 | 2026-10-14 | Ajuste mecánico con PCB y conectores reales, hermeticidad de la línea neumática y accesibilidad para instrumentación. |
| S3-S5 | Programar firmware MCU | Germán | 2026-09-28 | 2026-10-23 | Bring-up del MCU: clocks, GPIO, ADC, SPI/I2C, UART, drivers de cada periférico y una capa de comandos por consola para probar bloques de forma independiente. |
| S5 | Soldar 1ra PCB | Equipo | 2026-10-19 | 2026-10-20 | Montaje por etapas: primero alimentación, verificar rieles, y recién después poblar los bloques analógicos y digitales. |
| S5 | Testear y debuguear cada bloque por separado | Cada dueño de bloque | 2026-10-21 | 2026-10-24 | Con la PCB alimentada, validar cada bloque de forma aislada contra los cálculos del diseño de medio nivel. Registrar mediciones en la bitácora del repo. |
| S5 | Testear y debuguear los bloques juntos | Equipo | 2026-10-25 | 2026-10-27 | Integración: verificar que no aparezca acoplamiento, ruido inyectado ni caídas de riel al operar todo simultáneamente. |
| S5 | Realizar testeo en entorno de laboratorio | Equipo | 2026-10-26 | 2026-11-01 | Campaña de validación con instrumentos (fuente, osciloscopio, generador, carga). Tarea paraguas de los ocho tests siguientes. |
| S5 | Testeo de proceso de inflado y desinflado | Landeta | 2026-10-26 | 2026-10-28 | Validar control de bomba y válvula: tiempos, rampas, sobrepresión y desinflado controlado, con criterio de seguridad ante falla. |
| S5 | Testeo de medición de presión DC y AC | Landeta | 2026-10-26 | 2026-10-28 | Verificar cadena de presión estática (DC) y oscilométrica (AC): offset, ganancia, ruido y linealidad contra referencia calibrada. |
| S5 | Testeo de medición de pulso | Seba | 2026-10-27 | 2026-10-29 | Validar cadena ECG/pulso: ganancia, filtrado, rechazo de modo común y detección de latido con simulador o señal patrón. |
| S5 | Testeo de comunicación BLE | Germán | 2026-10-28 | 2026-10-30 | Emparejamiento, throughput, pérdida de paquetes y alcance con el nodo cuidador. |
| S5 | Testeo de guardado en microSD | Germán | 2026-10-28 | 2026-10-30 | Escritura continua, integridad del sistema de archivos ante corte de energía y tasa de datos sostenida. |
| S5 | Testeo de interfaces | Seba | 2026-10-29 | 2026-10-31 | Botones, display/indicadores y flujo de usuario completo, incluyendo estados de error. |
| S5 | Testeo de conexión RTC | Germán | 2026-10-30 | 2026-10-31 | Precisión de hora, respaldo por batería y consistencia del timestamp en los registros guardados. |
| S5 | Testeo de convertidores | Landeta | 2026-10-26 | 2026-10-31 | Rieles de alimentación: regulación de línea y carga, rizado, eficiencia, arranque y comportamiento de las protecciones. |

## Hito

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S5 | HITO: fin primer prototipo | Equipo | 2026-11-01 | 2026-11-01 | Demostración funcional completa en laboratorio + lista priorizada de cambios para el prototipo 2. |

## Prototipo 2

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S6 | Realizar cambios a la caja | Seba | 2026-11-02 | 2026-11-05 | Rediseño según hallazgos de ajuste, ergonomía y ruteo interno del prototipo 1. |
| S6 | Realizar cambios en la PCB buscando reducir tamaño | Cada dueño de bloque | 2026-11-02 | 2026-11-06 | Reducción de área: componentes más pequeños, doble cara, integración de bloques y eliminación de puntos de debug que ya cumplieron su función. |
| S6 | Realizar cambios en el firmware del MCU | Germán | 2026-11-02 | 2026-11-13 | Correcciones detectadas en la campaña de laboratorio, máquina de estados de medición y manejo de errores. |
| S6 | Fabricar 2da caja | Seba | 2026-11-06 | 2026-11-09 | Impresión y post-proceso de la caja revisada. |
| S6 | Mandar a hacer 2da PCB | Germán | 2026-11-07 | 2026-11-16 | Envío a fabricación. Es el camino crítico del proyecto: enviar sin esperar a cerrar el firmware. |
| S6 | Testear 2da caja | Seba | 2026-11-10 | 2026-11-11 | Verificación dimensional y de montaje con la nueva PCB. |
| S7 | Soldar 2da PCB | Equipo | 2026-11-17 | 2026-11-18 | Montaje por etapas, mismo procedimiento que la primera. |
| S7 | Testear bloques y comportamiento completo de la 2da PCB | Equipo | 2026-11-19 | 2026-11-20 | Repetir la batería de tests del prototipo 1 en versión reducida, comparando resultados contra la línea base registrada. |
| S7 | Probar 2da PCB en un entorno real | Equipo | 2026-11-21 | 2026-11-23 | Medición sobre usuario/simulador en condiciones de uso, no de laboratorio. |
| S7 | Testear consumo eléctrico | Landeta | 2026-11-21 | 2026-11-23 | Perfil de consumo por estado (reposo, medición, transmisión) y estimación de autonomía. |

## Hito

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S7 | HITO: fin segundo prototipo | Equipo | 2026-11-23 | 2026-11-23 | Prototipo reducido validado en entorno real y con consumo caracterizado. |

## Prototipo final

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S7 | Diseño de la última caja | Seba | 2026-11-16 | 2026-11-20 | Caja final: tamaño ajustado, terminaciones y montaje definitivo. Se diseña en paralelo al testeo del prototipo 2. |
| S7 | Diseñar la última PCB (tamaño pequeño y limpio) | Cada dueño de bloque | 2026-11-18 | 2026-11-22 | Layout final optimizado en área y prolijidad. Se inicia en paralelo con los tests del prototipo 2, incorporando cambios a medida que aparecen. |
| S7 | Mandar a hacer la última PCB | Germán | 2026-11-23 | 2026-11-27 | Fabricación express. Enviar a más tardar el 23-11 para alcanzar a recibir antes del cierre. |
| S7 | Fabricación de la última caja | Seba | 2026-11-23 | 2026-11-26 | Impresión y ensamblaje final. |
| S7 | Terminar firmware del MCU | Germán | 2026-11-16 | 2026-11-27 | Congelar funcionalidades, limpieza de código, documentación y versión etiquetada en el repositorio. |
| S7 | Testear todo en entorno real | Equipo | 2026-11-28 | 2026-11-30 | Validación final integrada del sistema completo y captura de evidencia para el informe y la defensa. |

## Hito

| Sprint | Tarea | Responsable | Inicio | Término | Descripción |
|---|---|---|---|---|---|
| S7 | HITO: cierre del proyecto | Equipo | 2026-11-30 | 2026-11-30 | Entrega del prototipo final, documentación y resultados. |
