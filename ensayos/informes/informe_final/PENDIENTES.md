# Informe final — registro de pendientes

Estado al 10 de diciembre de 2026, 22:30. Fuente del informe: `ensayos/informes/informe_final/`.
Marcar con `[x]` lo que se vaya cerrando.

---

## 1. Requisitos oficiales (descripción del proyecto) por resolver

Son los que evalúan. Todo lo que no aparece aquí quedó cerrado como cumplido o declarado (ver sección 5).

| Estado | ID | Qué falta | Quién |
|---|---|---|---|
| [ ] | ALM-2 | Confirmar que se probó una alarma fisiológica (FC > 120 LPM por ≥ 30 s o FC < 40 LPM por ≥ 10 s). La pide la demo mínima (punto 7). | Compañeros |
| [ ] | OFF-3 | `firmware/nodo_holter/MCU/python/offline/` implementa OFF-1 a OFF-6 (Pan-Tompkins o CNN, FC, calidad, figuras, resumen). Falta: correrlo sobre una sesión real y guardar el `informe.html`. Los modelos (Isolation Forest y CNN) no vienen entrenados. | Compañeros |
| [ ] | OFF-4 | Implementado en `calidad.py` (ventanas de 10 s); falta la corrida real. | Compañeros |
| [ ] | OFF-5 | Implementado en `informe.py` (figuras); falta la corrida real. | Compañeros |
| [ ] | OFF-6 | Implementado (`resumen.json`); falta la corrida real. | Compañeros |
| [ ] | EMB-4 | Decidir cómo se presenta la "falla de sensor": el firmware final no llama a `nibp_health.c`; solo detecta, al terminar el ciclo, que la presión no subió 20 mmHg (alarma 0x14). Declararlo así o confirmar que corrió otro firmware. | Ben |
| [ ] | ADV-3 | Métricas de HRV (bonificación; no suma mientras R-ECG esté incompleta). | Compañeros |

## 2. Ensayos propios por resolver

| Estado | ID | Qué falta |
|---|---|---|
| [ ] | VT-01 | Respuesta en frecuencia del ECG (no ejecutado). |
| [ ] | VT-02 | CMRR a 50 Hz (no ejecutado). |
| [ ] | VT-18 | Fuga al paciente (no medida; se defiende por las 180 kΩ del módulo). |
| [ ] | VT-17 | Sesión continua de 24 h (la más larga fue de 30 min). |
| [ ] | VT-23 | Pesar el equipo completo (límite 300 g; estimado 287 g). |
| [ ] | VT-06/08 | Modelo del tensiómetro de farmacia, n.º de sujetos y de pares, media y desviación estándar de PAS y PAD. |
| [ ] | VT-07 | Tiempo de inflado, tasa de desinflado y duración del ciclo en el prototipo final (sale de la imagen de WhatsApp, ver sección 3). |

Requisitos propios que **no se cumplen** y quedan declarados en el informe (no falta dato, solo dejarlos así):

| ID | Medido | Criterio |
|---|---|---|
| ECG-1 propio | SNR 16,0 dB en reposo, 6,2 dB al trotar | ≥ 20 dB / ≥ 10 dB |
| MON-3 propio | Alcance 5 m con línea de vista, 2 m con obstáculo | ≥ 10 m |
| VT-21 | Fuga ≈ 17 mmHg en 60 s (atribuida a la válvula) | < 12 mmHg |
| EMB-6 | Pulsador de eventos retirado por diseño | Marca en < 1 s |

## 3. Imágenes y gráficos

### Faltan (el informe muestra una caja roja)

| Estado | Archivo en `fig/` | Qué debe mostrar | Cómo |
|---|---|---|---|
| [ ] | `foto_prototipo_puesto.jpg` | Equipo real puesto: brazo, manga y electrodos. | Foto |
| [ ] | `panel_nodo_final.png` | Panel del nodo con el Holter real: ECG, FC, presión, batería y una alarma. | Captura del navegador |
| [ ] | `vt07_ciclo.png` | Ciclo de presión real en la PCB v2. | Copiar `Descargas/WhatsApp Image 2026-12-10 at 11.38.44.jpeg` a `fig/` |
| [ ] | `bajo_nivel_v2.pdf` | Esquemático de la PCB v2 re-exportado (el `holter v2.pdf` actual es antiguo y muestra TPS63070 y LM2596). | KiCad → Plot → PDF |
| [ ] | `block_diagram_medio_v2.png` | Diagrama de nivel medio actualizado: 3× AP63201, MCP6004, LSM6DS3, sin botones, módulo ECG en J23. | Editar el `.drawio` del Informe 3 |

### Pedidas en el texto, sin archivo aún

| Estado | Qué debe mostrar | Sección |
|---|---|---|
| [ ] | Foto real de la unidad abierta (al lado del render explotado). | 3, prototipo |
| [ ] | Foto de la OLED mostrando una alarma. | 3, operación |
| [ ] | Foto de la placa principal soldada, con el módulo ECG en J23. | 5, placas |
| [ ] | Diagrama de hilos del firmware sin el hilo de botones. | 5, firmware |

### Opcionales

| Estado | Qué | Para qué |
|---|---|---|
| [ ] | Envolvente oscilométrica real con PAM, PAS y PAD marcadas. | Respaldar PRE-5 y VT-08 |
| [ ] | Fotos de las iteraciones de PCB (v1, v1.5, v2). | Tabla de iteraciones y fallas (VAL-7) |

### Existen pero hay que corregir o rotular

| Estado | Archivo | Problema |
|---|---|---|
| [ ] | `medicion_ciclo_completo_inflado_y_acondicionado.png` | Es el banco ESP32 del 23-10 con el sensor anterior, y muestra la ruta AC con −8 dB en vez de +35 dB. Rotular como banco o reemplazar por `vt07_ciclo.png`. |
| [ ] | `interior_explotado.jpg`, `final_persona.jpg` | Son renders: rotularlos como tal y acompañarlos de fotos reales. |
| [ ] | `block_diagram.png` | Revisar que no quede un bloque de "nube" no implementado. |

## 4. Datos que contradicen el firmware final

`MCU_final` (v2.5.0, 10-12 14:19) no coincide con lo informado:

| Estado | Tema | Firmware | Informado | Efecto |
|---|---|---|---|---|
| [ ] | OLED | `OLED_ALWAYS_ON = 1` (siempre encendida) | Solo se enciende con alarmas | Los 3 mA se midieron sin OLED. Aun con ~15 mA extra la autonomía estimada baja de ~280 h a ~150 h: PWR-7 se mantiene. Confirmar qué `.uf2` se flasheó. |
| [ ] | Falla de sensor | `nibp_health.c` no se usa en producción | Detecta falla de sensor | Ver EMB-4 en la sección 1. |

### Contradicción adicional

| Estado | Tema | Detalle |
|---|---|---|
| [ ] | IMU | El README del procesamiento offline dice que "el IMU no existe en el hardware", pero la PCB v2 tiene un LSM6DS3 (U5). Confirmar si se montó; afecta ADV-4 y la descripción del bloque. |

## 5. Cerrado (para el registro)

| ID | Decisión o dato |
|---|---|
| R-ECG | Se usó un módulo AD8232 comercial en J23 como plan B por el error de ruteo (SDN) y los cortocircuitos de la PCB v2. Queda declarado y defendido; incumple la restricción del proyecto. |
| PRE-3 | Calibrado contra un tensiómetro de farmacia como referencia equivalente. 190 mmHg ≈ 350 mV (1,42 mV/mmHg). PAS/PAD a ≤ 8 mmHg. |
| PWR-3 | El módulo ECG trae 180 kΩ en serie por entrada; el AD8232 tiene ESD interno de 8 kV HBM; el módulo de carga trae protección ESD. Sin TVS propios. |
| PWR-4 | Con USB-C conectado la compuerta de Q12 sube a 5 V y corta el riel del módulo ECG. |
| PWR-6 | Apagado seguro bajo 6,0 V. Sugerencia: subir el umbral porque el riel de la bomba ahora es un *buck*. |
| PWR-7 | 3 mA medidos en el riel del pack (lógica + ECG); actuadores calculados; ~280 h estimadas. |
| VT-04 | Error ≤ 4 LPM a ~80 LPM en reposo; referencias: tensiómetro, banda deportiva de pulso y otros. |
| VT-22 | Rieles: 6 V → 5,96 V (pack a 7,6 V); 3 V → 2,92 V; 3,7 V → 3,66 V; 3,3 V → 3,22 V. |
| ALM-1, 3, 4, 5 | Probadas y funcionando. |
| ADV-1, 2, 4, 5 | No implementados (bonificación). |
| Botones y buzzer | Retirados por decisión de diseño: el paciente no puede alterar el examen. |
| Firmware en el repo | v2.5.0 copiado a `firmware/nodo_holter/MCU/` (+ `.uf2`) y `firmware/nodo_cuidador/Nodo/` el 11-12. Falta hacer commit y push desde VS Code. |

## 6. Pasar al informe (Claude)

- [ ] Reestructurar la tabla de cumplimiento: requisitos oficiales primero, propios después.
- [ ] Incorporar los datos de la sección 5 que aún no están (PWR-3, VT-22 completo, VT-04, ALM-1/3/4/5, OLED).
- [ ] Integrar `vt07_ciclo.png` y calcular desde ella los parámetros de VT-07.
