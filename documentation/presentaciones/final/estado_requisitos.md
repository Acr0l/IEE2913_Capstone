# Estado de los requisitos — propuesta para la lámina del marcador (10/12/2026)

Base: los 43 requisitos funcionales del Informe 4 (`02_problema.tex`) y los 19 comunes del documento de requisitos
(`04_requisitos_comunes.tex`): **62 en total**. La lámina decía 58 porque venía de la versión del Informe 1.

Fuentes de evidencia: bitácoras S1–S15, resultados del Informe 4, `MCU/python/offline` y los datos que entregó el
equipo el 10/12: frecuencia cardíaca (4 de error a 80 latidos por minuto), ciclo de presión (20 s de inflado y 30 s de
desinflado, pendiente ±0,5 mmHg/s), banda y ganancia del ECG "casi iguales a lo calculado", consumo de 3,6 mA en ECG,
masa sin medir pero sobre 300 g, sin funcionamiento de 24 h.

Criterio: **Cumple** = hay medición o inspección que lo respalda; **Parcial** = implementado, o medido solo en parte
de su criterio; **Pendiente** = sin evidencia en el repositorio; **No cumple** = medido o sabido fuera del criterio.
Cada fila es revisable: si alguien tiene evidencia que aquí no está, se cambia el estado y se recuenta.

| Resumen | Cumple | Parcial | Pendiente | No cumple | Total |
|---|---|---|---|---|---|
| ECG | 0 | 4 | 1 | 0 | 5 |
| Presión | 0 | 4 | 2 | 0 | 6 |
| Embebido | 1 | 5 | 0 | 0 | 6 |
| Offline | 2 | 4 | 0 | 0 | 6 |
| Alarmas | 1 | 1 | 3 | 0 | 5 |
| Alimentación | 0 | 4 | 3 | 0 | 7 |
| Monitoreo | 3 | 1 | 2 | 0 | 6 |
| Ergonomía | 0 | 1 | 0 | 1 | 2 |
| Comunes (COM, PCB, VAL) | 13 | 3 | 3 | 0 | 19 |
| **Total** | **20** | **27** | **14** | **1** | **62** |

## Funcionales

| ID | Estado | Evidencia / qué falta |
|---|---|---|
| ECG-1 | Parcial | Sesión real de 62,6 s: ≈20 dB de SNR en reposo (justo en el límite) y caídas bajo 10 dB con movimiento (Informe 4, `res.png`) |
| ECG-2 | Pendiente | CMRR sin medir |
| ECG-3 | Parcial | Banda y ganancia medidas ≈ diseño (equipo, sin cifra registrada); la pérdida de muestras no está medida |
| ECG-4 | Parcial | 4 latidos por minuto de error a 80 en reposo (5 %, en el límite); falta el rango 30–200 y en actividad hubo 13,2 de error (Informe 4) |
| ECG-5 | Parcial | Electrodo suelto y saturación detectados y marcados (VT-05); el tiempo de detección < 2 s no está cuantificado |
| PRS-1 | Parcial | Inflado a ≈180 mmHg en la primera medición (captura del panel); el inflado adaptativo no está mostrado |
| PRS-2 | Parcial | Ruta AC simulada con 34,7 dB; falta medirla en la placa |
| PRS-3 | Pendiente | Error estático y PAS/PAD contra referencia sin medir |
| PRS-4 | Parcial | Ciclo de 50 s (≤ 60 s); pendiente 3 ± 0,5 mmHg/s, que se sale de 2–3 por arriba; cortes de 300 mmHg y 180 s sin reportar |
| PRS-5 | Parcial | Método implementado en el firmware y en el offline; sin validar contra un tensiómetro |
| PRS-6 | Pendiente | Requiere un registro de 24 h, que no existe |
| EMB-1 | Parcial | RTC implementado; eventos a ±2 s del cronometraje (VT-24, no concluyente); deriva en 24 h sin medir |
| EMB-2 | Parcial | Escritura en microSD implementada; 3 × 310 MB cabe en 1 GB, pero no hay sesiones de 24 h |
| EMB-3 | Cumple | Archivo binario con CRC por trama, leído por el offline desde la tarjeta o desde la copia del panel |
| EMB-4 | Parcial | Saturación, ruido y electrodo suelto detectados; batería baja y fallas de bomba o válvula sin evidencia |
| EMB-5 | Parcial | Máquina de estados implementada (Informe 4); watchdog de 2 s sin evidencia |
| EMB-6 | Parcial | Botón registra eventos; latencia < 1 s no medida (VT-24 a ±2 s) |
| OFF-1 | Parcial | Procesa sesiones completas (24 h sintéticas en ≈2 min) descartando solo tramas con CRC inválido; no procesa IMU |
| OFF-2 | Cumple | Filtros implementados tal como los pide el requisito (`ecg.py`, `presion_yang.py`), probados con sesión sintética |
| OFF-3 | Parcial | Isolation Forest implementado; la CNN está escrita pero sin entrenar (se usa Pan-Tompkins) |
| OFF-4 | Parcial | Excluye y reporta el porcentaje descartado; la meta de 80 % utilizable no está medida con datos reales |
| OFF-5 | Cumple | Gráficos de ondas R y de envolventes en el informe HTML |
| OFF-6 | Parcial | Frecuencia mínima, media y máxima sí; presión por período diurno/nocturno y descenso nocturno no |
| ALM-1 | Pendiente | Sin evidencia de umbrales configurables desde el nodo |
| ALM-2 | Pendiente | Sin evidencia de alarmas fisiológicas con duración mínima |
| ALM-3 | Parcial | Detección de electrodo suelto y saturación en el firmware; envío como alarma sin evidencia |
| ALM-4 | Cumple | Latencia media de 102 ms (VT-LAT) |
| ALM-5 | Pendiente | Registro de alarmas y ACK en la microSD sin evidencia |
| PWR-1 | Parcial | Rieles funcionando en la v2; tolerancia en todo el rango del pack sin medir (VT-22) |
| PWR-2 | Parcial | Medición de batería implementada (ADS1015 conmutado); error y consumo sin medir |
| PWR-3 | Pendiente | Corriente de fuga sin medir; TVS y PTC sin parte elegida (Informe 4) |
| PWR-4 | Parcial | Corte por hardware en el esquemático v2; sin ensayo |
| PWR-5 | Pendiente | Falta el procedimiento escrito |
| PWR-6 | Pendiente | Apagado seguro a 6,0 V sin evidencia |
| PWR-7 | Parcial | ≈15 días estimados con consumos medidos (1,1 Wh/día); falta el perfil completo o una corrida real |
| MON-1 | Cumple | Pantalla y panel muestran ECG, frecuencia y batería (`dashboard.png`) |
| MON-2 | Cumple | Perfil GATT propio en uso por el panel |
| MON-3 | Cumple | Pérdida de 3,83 % (VT-LAT) |
| MON-4 | Pendiente | Reconexión automática sin ensayo |
| MON-5 | Pendiente | Reenvío de alarmas sin ensayo |
| MON-6 | Parcial | Hilos separados en la arquitectura Zephyr; sin inspección registrada |
| ERG-1 | No cumple | Masa sin medir, pero sobre 300 g con las baterías |
| ERG-2 | Parcial | Caja diseñada sobre la manga; no probada durmiendo |

## Comunes

| ID | Estado | Evidencia / qué falta |
|---|---|---|
| COM-1 | Cumple | PCB v2 fabricada y soldada (bitácora S15) |
| COM-2 | Cumple | Revisar: el BMS es un módulo comercial, pero en energía y no en el problema central |
| COM-3 | Cumple | AD8232 y ADS1015 con circuito de aplicación propio |
| COM-4 | Cumple | La SuperMini es el MCU; el diseño electrónico es propio |
| COM-5 | Cumple | Selección justificada en los informes |
| COM-6 | Parcial | Fusibles, flyback, switches y BMS; protección ESD pendiente |
| COM-7 | Cumple | GATT y formato de trama documentados; enlace validado (VT-LAT) |
| PCB-1 | Cumple | Esquemático, layout, BOM y archivos de fabricación en `hardware/kicad/holter v2` |
| PCB-2 | Pendiente | Contar las placas fabricadas (principal v1, v1.5, v2, bomba, válvula, interfaz, baterías) contra el máximo de 5 |
| PCB-3 | Pendiente | Depende de PCB-2 |
| PCB-4 | Pendiente | Sin registro de la aprobación docente |
| PCB-5 | Cumple | Serigrafía con grupo, bloque, versión y fecha |
| VAL-1 | Cumple | Especificaciones cuantitativas en el documento de requisitos |
| VAL-2 | Parcial | Formato qué/métrica/evidencia definido; solo existe la lámina del punto 4 de la demo |
| VAL-3 | Parcial | Este conteo |
| VAL-4 | Cumple | Ensayos por bloque con jumpers de aislación |
| VAL-5 | Cumple | Atenuador para ECG, banco de presión, sesión sintética para el offline |
| VAL-6 | Cumple | Bitácoras, figuras y capturas en el repositorio |
| VAL-7 | Cumple | Iteraciones de PCB y decisiones documentadas |

## Horas de trabajo

Bitácoras S1–S15: **429 h-persona** (las reuniones y tutorías de los tres cuentan ×3), más **60 h** de las dos últimas
semanas sin bitácora: **≈ 490 h**.
