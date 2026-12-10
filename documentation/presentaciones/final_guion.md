# Presentación final — hilo y guion (borrador 1)

**Formato:** 30 min · tres presentadores · estética de keynote (lanzamiento de producto).
**Fuentes de la pauta:** `Rubrica Presentacion_final.xlsx`, `programa.pdf` (PRE-3 a PRE-5), `restricciones_comunes.pdf`
(PRE-3, PRE-4, VAL-2, VAL-3, VAL-7) y la demostración mínima de `documentation/requisitos` (§ demo mínima).

---

## 1. La idea en una frase

> **Un día completo del corazón, en un solo equipo, con alguien del otro lado.**

Todo lo que se diga o se muestre tiene que empujar una de esas tres cosas: *24 horas* (ECG continuo + presión),
*un solo equipo* (hoy son dos exámenes y dos aparatos) y *alguien del otro lado* (el nodo cuidador y sus alarmas).
Es el mismo recurso del iPhone 2007 ("un iPod, un teléfono, un comunicador… no son tres equipos, es uno") y da el
remate del acto 1.

El homenaje al Macintosh de 1984 es el momento en que Jobs lo saca del bolso. Aquí: se levanta la manta y se dice
el nombre. El equipo está apagado; no enciende solo ni saluda. Se enciende después, en la demo.

---

## 2. Qué dice la pauta y qué implica

| Ítem de la rúbrica | Peso | Qué lo gana |
|---|---|---|
| **Funcionamiento**: % de cumplimiento de especificaciones y requerimientos | **45** | Mostrar cuántos requisitos se cumplen, con número medido y ensayo que lo respalda. |
| **Prototipo**: presentación profesional y correcto montaje · electrónica y placas terminadas y profesionales | **25** | La caja, las PCB a la vista, el montaje limpio. |
| **Presentación**: set-up experimental adecuado (5) · explica el trabajo realizado (5) · todos participan activamente (3) · lenguaje técnico y formal (3) | **30** | Demo ordenada, relato del trabajo, reparto parejo, vocabulario de ingeniería. |
| **Conocimientos**: "conocimiento total del proyecto" | factor que descuenta sobre todo lo anterior | Cualquiera responde sobre cualquier bloque; pueden interrogar por separado. |
| Descuentos | — | Atraso respecto del horario · interrogación o cuaderno (bitácoras). |

Además, el programa dice que la final debe **retomar brevemente el contexto, con el foco en demostrar cumplimiento de
especificaciones** (PRE-3), y que antes de cada demostración hay que decir **qué se demuestra, con qué métrica y qué
evidencia se verá** (PRE-3 de restricciones, VAL-2). "No basta con mostrar que funciona" (VAL-3).

**Consecuencia:** el 70 % de la nota (funcionamiento + prototipo) no se gana con el relato sino con evidencia.
La keynote es el envoltorio; el contenido tiene que ser una verificación de requisitos. La buena noticia es que el
formato Apple sirve para eso: una cifra enorme por lámina, con su ensayo debajo.

---

## 3. Qué le falta a tu esquema

Tu esquema: 1.1 problema → 1.2 el camino y la manta → 1.3 revelación → 2 características → 3 demo.
El arco funciona. Lo que falta o hay que mover:

1. **Demasiado contexto.** 1.1 + 1.2 + 1.3 son la mitad de tu esquema y la pauta pide contexto *breve*. Propuesta:
   todo el acto 1 en 4 minutos.
2. **No hay verificación cuantitativa.** Es el 45 %. El bloque de "características" tiene que ser *requisito → valor
   medido → ensayo VT-xx*, y cerrar con un marcador: "N de 58 requisitos verificados".
3. **"Certificaciones" no se puede decir.** El equipo no tiene ninguna y el documento de requisitos lo declara no
   diagnóstico. Lo correcto es "normas usadas como referencia de diseño": IEC 60601-1, IEC 60601-2-47, ANSI/AAMI EC13,
   guía ESH. Afirmar una certificación ante profesores es un riesgo gratuito.
4. **El nodo cuidador y el dashboard no aparecen**, y son tres de los ocho puntos de la demo mínima (registro y
   dashboard, comunicación y descarga por cercanía, alarmas con ACK). Falta un cuarto rol: *la familia*.
5. **La demo no está amarrada a los 8 puntos mínimos.** Cada uno debe verse o respaldarse con su ensayo previo.
6. **El paciente y el doctor casi no hablan.** "Todos participan activamente" son puntos de la rúbrica, y la nota
   individual de dominio técnico (O<sub>i</sub>) pesa 50 % de la nota individual. Un paciente mudo arriesga su nota.
7. **Lenguaje técnico y formal** es un ítem evaluado. Los personajes pueden existir como puesta en escena, pero quien
   habla lo hace como ingeniero: unidades, bandas, criterios de aceptación.
8. **Fallas e iteraciones** (VAL-7): ocultarlas descuenta; contarlas bien es además la parte más humana del relato.
9. **Las placas** (parte del 25 %): en tu esquema el equipo aparece solo cerrado. Hay que mostrar la electrónica.
10. **Pasar el único prototipo al jurado antes de la demo** es arriesgar el 45 %. Se pasa una maqueta.
11. **El plan B** no está. El atraso descuenta.

---

## 4. Personajes y reparto

Los personajes son vestuario, no actuación: cada uno sigue siendo el ingeniero de sus bloques.

| Rol en escena | Función dramática | Bloques que defiende (propuesta según el anexo de responsables) |
|---|---|---|
| **El presentador** (cuello de tortuga negro) | Conduce, revela, y en la demo es *la familia*: sostiene el nodo cuidador | Presión y alimentación |
| **El médico** (delantal) | Voz clínica en el acto 1; instala el equipo; dice qué se va a medir y con qué criterio | ECG e interfaz |
| **El paciente** (ropa de calle) | Lleva el equipo; mientras se mide, explica qué está haciendo el firmware | MCU, almacenamiento, BLE y nodo cuidador |

Tiempo de palabra objetivo: **un tercio cada uno**. El presentador tiene los actos 1 y la revelación; para compensar,
en los actos 2 y 3 habla menos que los otros dos. Quién toma cada rol lo deciden ustedes; lo que importa es que el rol
calce con los bloques de cada uno, porque las preguntas van a ir ahí.

---

## 5. Escaleta (30 min)

| Min | Bloque | Quién | En escena | En pantalla | Pauta que cubre |
|---|---|---|---|---|---|
| 0:00–2:00 | **1.1 El problema** | Presentador + médico | Sala con luz normal; el equipo ya está bajo la manta negra, sobre un pedestal. El presentador parte hablando. Tres láminas, tres cifras. El médico toma la tercera: qué es un Holter, qué es un MAPA, por qué hoy son dos exámenes. | "27 %" (muertes por enfermedad cardiovascular en Chile) → "24 h" → "2 exámenes, 2 equipos". | Contexto breve (PRE-3) |
| 2:00–3:00 | **1.1b El espacio** | Médico | Una sola lámina de mercado: hospitalario, registro puntual, bajo costo por separado. | Cuatro productos. Ninguno une ECG continuo, presión ambulatoria y aviso al cuidador. | Explica el trabajo |
| 3:00–4:30 | **1.2 El camino** | Los tres, una frase cada uno | Línea de tiempo rápida. Cada uno cuenta **una** cosa que falló y qué cambió. | Protoboard → PCB v1 → v1.5 → v2. Contadores: commits, placas, ensayos, horas de bitácora. | VAL-7, todos participan |
| 4:30–7:00 | **1.3 La revelación** | Presentador | "Todo eso cabe aquí." Levanta la manta y dice el nombre y la frase. El equipo está apagado. Entrega al jurado **la maqueta** (caja impresa con peso real), no el prototipo. | El equipo en estudio, la frase de las tres cosas y el video del producto (vuelta a la electrónica, cierre de la caja). | Prototipo profesional |
| 7:00–10:00 | **2.1 Por dentro** | Cada uno su bloque | Abren la segunda unidad (o la misma, sin tapa) sobre la mesa, con cámara cenital si hay. Un minuto por persona. | Vista explotada con etiquetas → cada placa a pantalla completa con su serigrafía real → diagrama de bloques. | Electrónica y placas (25 %) |
| 10:00–16:00 | **2.2 Lo que cumple** | Rotando por bloque | Una cifra por lámina. Formato fijo: requisito · valor medido · criterio · ensayo. Seis a ocho cifras, dos por persona. | Número grande; abajo, en gris, "ECG-4 · VT-04 · criterio ≤ 5 %". Gráfico del ensayo al costado. | **Funcionamiento (45 %)**, VAL-3 |
| 16:00–17:00 | **2.3 El marcador** | Médico | Lámina única y honesta. | "N de 58 requisitos verificados" + lo parcial y lo pendiente, con nombre. Normas de referencia. Costo de materiales frente al comercial. | Funcionamiento, VAL-7 |
| 17:00–30:00 | **3 La demo** | Médico conduce; paciente y presentador ejecutan | Ver sección 6. El último paso es "Una cosa más": el registro de las últimas 24 horas del paciente, que es la evidencia del punto de almacenamiento. Los 20 s finales son la frase y el nombre. | Panel del nodo cuidador en vivo dentro de la lámina + lista de 8 puntos que se van marcando. | Set-up experimental, demo mínima, PRE-3, 24 h de registro |

Las preguntas no están en la escaleta: son tiempo aparte del equipo evaluador. El detalle lámina por lámina está en
`final_timings.md`.

---

## 6. La demo, paso a paso

Cada paso se abre igual, en una frase del médico: **"Vamos a demostrar X; la métrica es Y; lo van a ver en Z."**
En pantalla, una lista de ocho puntos que se marcan de a uno: al jurado le queda fácil poner la nota.

| # | Punto de la demo mínima | En vivo | Métrica que se anuncia | Respaldo previo |
|---|---|---|---|---|
| 1 | Señal cardiovascular con electrónica propia y FC | El médico pone los electrodos; aparece el ECG y la FC. El paciente explica la cadena: AD8232, banda, 250 Hz, detección de R. | FC contra una referencia (pulsómetro u oxímetro en el dedo): error ≤ 5 % | VT-04 |
| 3 | Filtrado analógico y digital | Mismo trazo, crudo y filtrado, lado a lado. El paciente mueve el brazo: artefacto y corrección. | Reducción visible de ruido; relación señal-ruido medida en el ensayo | VT-01, OFF-2 |
| 4 | Calibración de presión y control de bomba y válvula | El presentador inicia una medición. Son ~60 s: mientras infla, explica rutas DC/AC, tasa de desinflado y las tres capas de corte. | PAS/PAD contra un tensiómetro comercial en el otro brazo; tasa 2–3 mmHg/s | VT-06, VT-07, VT-08 |
| 5 | Registro con marca temporal y dashboard | Se ve llegar el dato al dashboard: señal, FC, presión, batería, fallas. Se abre el archivo de la microSD con sus tramas. | Marca temporal correcta; tramas sin CRC inválido | VT-11 |
| 7a | Alarma técnica con ACK | El médico desconecta un electrodo. Suena el nodo cuidador en manos del presentador, que confirma. | Latencia < 10 s; el ACK queda registrado | VT-05, VT-LAT |
| 7b | Alarma fisiológica experimental con ACK | El paciente sube la FC (sentadillas) o se baja el umbral a la vista. Alarma y confirmación. | Dispara al cruzar el umbral declarado | ALM |
| 6 | Comunicación con el nodo cuidador, pérdida y descarga por cercanía | El presentador sale de la sala con el nodo; vuelve; reconecta y se descargan los pendientes. | Reconexión automática y reenvío sin pérdida | MON |
| 8 | Prototipo en PCB | Ya mostrado en 2.1; se levanta la tapa un segundo. | — | COM-1 |
| 2 | Batería de 7,4 V, 24 h de almacenamiento y autonomía | No se puede esperar un día: se muestra el nivel en vivo y la curva del ensayo. Cierra la demo con "Una cosa más": el registro de 24 h del paciente. | Autonomía medida ≥ 24 h | VT-09, VT-17 |

**El panel dentro de la lámina.** El nodo cuidador sirve su panel como página web en su propia red
(`http://192.168.4.1`, red `cuidador_g2`). Si la presentación corre en el navegador, como las láminas HTML de
`final/html/`, una lámina puede incrustar esa dirección y el panel queda vivo y operable ahí mismo. Condiciones:

- El computador que proyecta tiene que estar conectado a la red del nodo, así que queda sin internet: todo lo demás
  de la presentación debe ser local (tipografía, imágenes y videos ya lo son).
- Lo copiado desde la microSD vive en el almacenamiento del navegador, y un panel incrustado guarda aparte de uno
  abierto en su propia pestaña. El registro de 24 h hay que bajarlo el día anterior desde la misma presentación, en
  el mismo computador y navegador.
- Una vez que se hace clic dentro del panel, el teclado deja de pasar láminas: la lámina necesita un botón visible
  para avanzar.
- PowerPoint, Keynote y Canva no incrustan una página local viva; ahí la alternativa es un enlace que abre el
  navegador y volver con Alt+Tab.

**Plan B.** Un video de cada paso grabado el día anterior, en la misma presentación, una tecla más allá. Una frase
acordada para saltar a él ("lo vemos en el registro de ayer") y un responsable de decidirlo. La demo se ensaya con
cronómetro al menos tres veces completas, con el proyector real si se puede.

**Dos unidades.** Si existe una segunda placa, una va puesta en el paciente y otra abierta en la mesa. Si no, la
maqueta que circula por el jurado es una caja impresa con lastre.

---

## 7. Láminas y material

Reglas de estilo: fondo negro, una idea por lámina, cifra o imagen a pantalla completa, texto mínimo en gris claro,
una sola tipografía, sin viñetas. Las "listas de características" van como grilla de recuadros, no como texto.

**Ya existe** (`hardware/mecanica/holter_v2/renders/`): 13 tomas (interior, explotado, macro de pantalla, caja
abierta, seis ángulos de la caja, sobre el brazalete, en persona) y el video de 14 s. Las PCB salen con su cobre y
serigrafía reales.

**Falta producir:**

| Material | Para qué lámina | Cómo |
|---|---|---|
| Silueta del equipo a contraluz | Momento previo a la revelación | Render nuevo, mismo modelo |
| Explotado con etiquetas por bloque | 2.1 | Render existente + rótulos |
| Cada placa sola, cenital | 2.1 | Render nuevo |
| Fotos reales del proceso | 1.2 | Las que ya tengan; si no, las bitácoras |
| Video de uso real, 3 planos de 5 s | 1.3 | Teléfono: ponerse el brazalete, caminar, la pantalla en la manga |
| Gráfico de cada ensayo | 2.2 | Salen de `ensayos/` |
| Registro de 24 h del paciente | Último paso de la demo | Es el ensayo VT-17, hecho el día anterior |
| Captura del dashboard | Plan B | Grabación de pantalla |

---

## 8. Datos que hay que tener antes de armar las láminas

Nada de esto lo puedo inventar; sin estos números el bloque 2.2 no existe.

- **El marcador de requisitos.** La matriz de trazabilidad del documento sigue en "58 requisitos, 0 verificados"
  (estado de la primera presentación) y la tabla de resultados del Informe 4 está con marcadores sin llenar.
- **Las seis a ocho cifras de 2.2**, cada una con su ensayo: error de FC, banda y ganancia del ECG, error de presión
  tras calibrar, duración del ciclo, latencia de alarma (hay un dato: 102 ms de media en VT-LAT), autonomía (el
  informe estima ≈ 52 h; falta medirla), tramas perdidas, masa (el límite es 300 g).
- **Costo de materiales por unidad** y el precio de los cuatro equipos comerciales, con fuente.
- **Fuente de la cifra de apertura.** El documento cita ≈ 27 % de las muertes anuales en Chile.

---

## 9. Riesgos

| Riesgo | Mitigación |
|---|---|
| La demo falla en vivo | Video por paso + ensayos hechos antes (la pauta exige que cada punto esté ensayado antes del día) |
| El relato se come el tiempo de la evidencia | Acto 1 cronometrado en 4:30; si se pasa, se corta 1.1b |
| Suena a comercial y no a ingeniería | En los actos 2 y 3, cada frase lleva una unidad o un criterio |
| Un integrante habla poco | Reparto por tercios; el paciente narra el firmware mientras lo miden |
| Preguntas sobre un bloque ajeno | Una ronda de preguntas cruzadas entre ustedes: cada uno defiende el bloque de otro |
| El jurado daña el prototipo | Circula la maqueta |
| Atraso al partir | Montaje probado; llegar con el equipo ya instalado salvo los electrodos |

---

## 10. Decisiones abiertas

1. ¿Hay segunda unidad funcional, o solo una?
2. ¿Quién toma cada rol?
3. ¿Hay ensayo de 24 h hecho o agendado?

Resuelto: el producto se llama **GSB3000** (Germán, Seba y Benja); las preguntas van fuera de los 30 minutos; la
sala no se oscurece.
