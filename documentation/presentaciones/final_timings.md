# Presentación final — punteo de tiempos y láminas

Cruza la escaleta de `final_guion.md` (sección 5) con las 28 láminas de `final/laminas/`.
Los tiempos son de reloj corrido desde la primera palabra. "P" = presentador, "M" = médico, "Pa" = paciente.

Los 30 minutos son de presentación y demo: las preguntas son tiempo aparte del equipo evaluador. La sala está con
luz normal. La lámina 01 (trazo de ECG) es la pantalla de espera mientras entra el jurado; el reloj parte con la 02.

## Marcas de control

Cinco horas que hay que cumplir aunque lo de en medio se mueva. Alguien las lleva en un cronómetro a la vista.

| Reloj | Tiene que estar pasando | Si no se llegó |
|---|---|---|
| 4:30 | Lámina 08, P camina a la manta | Saltarse la 05 (mercado) |
| 7:00 | Equipo revelado, maqueta en manos del jurado | Saltarse la 13 |
| 17:00 | Lámina 24, empieza la demo | La 21 se pasa sin leerla; la 23 se nombra en una frase |
| 23:45 | Presión y registro ya demostrados | El punto 6 (pérdida y descarga) va al video de respaldo |
| 29:00 | Los ocho puntos marcados | Se salta el margen y se va directo a la 28 |

## Acto 1 — El problema y el camino (0:00–4:30)

| Reloj | Dura | Lámina | Quién | Qué pasa |
|---|---|---|---|---|
| 0:00 | 0:40 | 02 problema_cifra | P | Parte hablando. La cifra de muertes cardiovasculares. |
| 0:40 | 0:40 | 03 problema_24h | P | Por qué importa mirar un día entero y no un minuto. |
| 1:20 | 0:40 | 04 problema_dos_examenes | M | Qué es un Holter, qué es un MAPA, por qué hoy son dos equipos. |
| 2:00 | 1:00 | 05 problema_mercado | M | Lo que existe hoy: ninguno hace las tres cosas. |
| 3:00 | 0:45 | 06 camino_linea | P, M, Pa | De la protoboard a la v2; los contadores. |
| 3:45 | 0:45 | 07 camino_fallas | P, M, Pa | Una falla y un cambio por persona. |

## Revelación (4:30–7:00)

El equipo está apagado bajo la manta. No enciende ni saluda: se destapa y se nombra.

| Reloj | Dura | Lámina | Quién | Qué pasa |
|---|---|---|---|---|
| 4:30 | 0:20 | 08 manta | P | "Todo eso cabe aquí", mientras camina al pedestal. |
| 4:50 | 0:30 | 09 revelacion | P | Levanta la manta y dice el nombre. |
| 5:20 | 0:30 | 10 tres_cosas | P | "Un Holter. Un monitor de presión. Un aviso a quien te cuida." |
| 5:50 | 0:20 | 11 es_uno | P | "No son tres equipos. Es uno." Entrega la maqueta al jurado. |
| 6:10 | 0:30 | 12 video | P | Corre el video; P lo comenta encima mientras la maqueta circula. |
| 6:40 | 0:20 | 13 en_persona | P | "Un día completo, puesto." Pa pasa al frente. |

## 2.1 Por dentro (7:00–10:00)

| Reloj | Dura | Lámina | Quién | Qué pasa |
|---|---|---|---|---|
| 7:00 | 1:00 | 14 por_dentro | M | Vista explotada: recorre los bloques numerados. Se abre la unidad sobre la mesa. |
| 8:00 | 1:00 | 15 placa_principal | Pa | Microcontrolador, almacenamiento, radio. |
| 9:00 | 1:00 | 16 placas_interfaz_baterias | M y P | M la interfaz (0:35); P las baterías y la carga (0:25). |

## 2.2 Lo que cumple (10:00–16:00)

Formato fijo por lámina: requisito, criterio, valor medido, ensayo.

| Reloj | Dura | Lámina | Quién | Qué pasa |
|---|---|---|---|---|
| 10:00 | 1:20 | 17 cumple_fc | M | Error de frecuencia cardíaca, ensayo VT-04. |
| 11:20 | 1:20 | 18 cumple_presion | P | Error de presión tras calibrar, ensayo VT-06. |
| 12:40 | 1:20 | 19 cumple_alarma | Pa | Latencia de alarma al cuidador. |
| 14:00 | 1:00 | 20 cumple_autonomia | P | Autonomía frente al criterio de 24 h. Mientras tanto, M cierra la unidad y le pone el brazalete a Pa. |
| 15:00 | 1:00 | 21 caracteristicas | Pa | El resto de las cifras en lista; se leen tres, no todas. |

## 2.3 El marcador (16:00–17:00)

| Reloj | Dura | Lámina | Quién | Qué pasa |
|---|---|---|---|---|
| 16:00 | 0:40 | 22 marcador | M | Cuántos de los 58 requisitos están verificados, y cuáles quedan parciales o pendientes. |
| 16:40 | 0:20 | 23 normas | M | Normas usadas como referencia de diseño. No son certificaciones. |

## 3 La demo (17:00–30:00)

Trece minutos. En pantalla va el panel del nodo cuidador en vivo, con la lista de ocho puntos al costado; la lámina
25 es la plantilla que anuncia cada paso. M abre cada paso con la misma frase: qué se demuestra, con qué métrica y
dónde se va a ver.

| Reloj | Dura | En pantalla | Punto | Quién | Qué pasa |
|---|---|---|---|---|---|
| 17:00 | 0:30 | 24 demo_lista | — | M | Presenta los ocho puntos. |
| 17:30 | 1:45 | 25 → panel | 1 ECG y frecuencia | M, Pa | M pone los electrodos; Pa explica la cadena de adquisición. |
| 19:15 | 1:00 | 25 → panel | 3 Filtrado | Pa | Trazo crudo y filtrado; mueve el brazo. |
| 20:15 | 2:15 | 25 → panel | 4 Presión | P | Inicia la medición (unos 60 s) y explica mientras infla. Compara con el tensiómetro de referencia. |
| 22:30 | 1:15 | 25 → panel | 5 Registro | Pa | El dato llega al panel; se abre el archivo de la microSD. |
| 23:45 | 1:00 | 25 → panel | 7a Alarma técnica | M, P | M suelta un electrodo; suena el nodo en manos de P, que confirma. |
| 24:45 | 1:00 | 25 → panel | 7b Alarma fisiológica | Pa, P | Pa sube la frecuencia o se baja el umbral a la vista; P confirma. |
| 25:45 | 1:30 | 25 → panel | 6 Pérdida y descarga | P, Pa | P se aleja con el nodo y vuelve; Pa narra la reconexión y la descarga. |
| 27:15 | 0:20 | panel | 8 Prototipo en PCB | Pa | Se levanta la tapa. |
| 27:35 | 0:30 | 25 → panel | 2 Batería y autonomía | Pa | Nivel en vivo y curva del ensayo. |
| 28:05 | 0:15 | 26 una_cosa_mas | 2 | P | "Una cosa más." |
| 28:20 | 0:40 | 27 cierre_24h | 2 | Pa | El registro de sus últimas 24 horas: la evidencia del almacenamiento. |
| 29:00 | 0:40 | 24 demo_lista | — | M | Los ocho puntos marcados. Margen para lo que se haya atrasado. |
| 29:40 | 0:20 | 28 cierre_frase | — | P | La frase y el nombre. Fin a las 30:00. |

## Tiempo en escena por persona

Suma de los tramos de arriba, sin contar el margen.

| Rol | Tiempo aproximado |
|---|---|
| Presentador | 11 min |
| Médico | 9:45 |
| Paciente | 9 min |

Respecto del guion, pasaron al médico el mercado (05), la vista explotada (14) y el marcador (22–23), y al paciente
el registro de 24 horas (27), para acercar el reparto a tercios.

## Donde las láminas y el guion no calzan

1. **La 25 existe solo para presión.** Faltan las variantes de los otros siete puntos.
2. **2.2 tiene cuatro cifras, no las seis a ocho del guion**, y solo la latencia de alarma está medida. Con más
   cifras medidas, cada lámina nueva toma 0:45 y se descuenta de la 21.
3. **El guion pide un diagrama de bloques en 2.1** y un costo en 2.3; no hay lámina para ninguno.
4. **Con una sola unidad**, la misma que sale de la manta se abre en 2.1 y hay que cerrarla e instalarla antes de
   las 17:00. El punteo lo pone durante la lámina 20; si hay segunda unidad, el paciente entra con ella ya puesta.
5. **El panel en vivo** no cabe en una imagen: la demo necesita la presentación corriendo en el navegador (ver
   `final_guion.md`, sección 6).
