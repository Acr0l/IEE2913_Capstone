# FC y PAS/PAD/PAM: análisis y veredicto sobre invertir la RAM libre

**Contexto.** El firmware usa ~40 % de la RAM estática del nRF52840 (~100 de 256 KB), así que quedan ~150 KB. El histórico de la SD suma ~7 KB (`SINCRONIZACION_HISTORICO.md`). La pregunta es si conviene gastar parte de lo que queda en mediciones más exactas.

## Revisión conservadora (oct. 2026): reemplaza el plan de ~30 KB de abajo

La pregunta fue más estrecha: ¿se puede hacer más **preciso y estable** lo que ya hay, sin complejizarlo al punto de que meta más ruido? Se probó con experimentos reproducibles en el PC (`Nodo/test/experimentos/`) antes de opinar.

### Veredicto
| Qué | Decisión | Por qué |
|---|---|---|
| FC: detector y mediana de 5 R-R | **No cambiar** | En reposo y con ruido moderado ya da la FC exacta. La mediana de 5 R-R (~4 s a 75 lpm) es el punto medio: más latidos = más retardo sin quitar artefactos (que llegan seguidos); menos = más ruido. |
| FC: Pan-Tompkins en C | **No portar** | Con el mismo artefacto de movimiento que engaña al detector actual (saltos de ~0,9 mV cada 1 s), Pan-Tompkins también falla: FC 139 contra 147 del actual (real: 75). No hay ganancia. |
| FC: plantilla de QRS | **No ahora** | La versión simple se "engancha" a una forma equivocada y rechaza los latidos reales (FC 15 con movimiento). Hacerla robusta exige reglas de aprendizaje y reinicio: justo la complejidad que se quiere evitar. Lo que de verdad separa movimiento de latidos es un acelerómetro (el IMU previsto). |
| Presión: amplitud por latido + cruces interpolados | **Sí** (el único cambio que vale la pena) | Ver abajo: elimina un sesgo de 8–16 mmHg en la PAD con pulsos de forma realista y resiste un artefacto corto. Dos parámetros nuevos, ninguno fisiológico. |
| Presión: filtrado de fase cero solo | No, por sí solo | Mejora < 1 mmHg. Viene gratis con el cambio anterior. |
| Presión: razones variables o ajuste de modelo | **No sin datos de referencia** | La literatura muestra que las razones fijas son inexactas entre personas (las verdaderas varían mucho; 0,2 de error de razón ≈ 8 mmHg), pero cualquier alternativa también se calibra con datos. Sin VT-08 es una apuesta. |
| Presión: las razones 0,70/0,65 | **Revisar con VT-08** | Son la mayor fuente de error que queda. Lo habitual en la literatura es una razón diastólica **mayor** que la sistólica (los valores clásicos citados son ~0,55/0,85); 0,70/0,65 es poco común. Vale la pena saber de dónde salieron y ajustarlas con 10–20 personas contra un tensiómetro validado. |

### Experimento de presión (`presion_oscilometrico.js`)
Desinflado sintético a 3 mmHg/s, envolvente gaussiana conocida (PAM 93), 20 repeticiones por FC, con ruido y variabilidad del R-R del 4 %. La "verdad" es el cruce exacto de las mismas razones (0,70/0,65) sobre la envolvente: se mide solo el error **numérico** del método, no el de las razones. Error = estimado − verdad (media ± DE, mmHg):

| Pulso | FC | Actual PAS / PAM / PAD | Por latido, sin ECG, interpolado |
|---|---|---|---|
| Senoidal | 50–110 | sesgo ≤ 1,2 en las tres (DE de la PAM 1–1,7) | sesgo ≤ 0,6 (DE de la PAM 0,8–2,5: la PAM no mejora) |
| Forma realista (sistólico + onda dícrota) | 50 | −1,1 / 0,4 / **+15,0** | −0,9 / −1,0 / 0,6 |
| | 70 | −0,3 / 0,9 / 0,1 | −0,6 / 0,2 / −0,5 |
| | 90 | −0,7 / 0,8 / **+8,1** | −0,4 / −0,3 / −0,4 |
| | 110 | −1,6 / 0,7 / **+15,7** | −1,1 / −0,6 / 0,5 |
| Realista + 1 s de movimiento a 140 mmHg | 50–110 | **inválida** las 80 veces | válida, mismos errores (±1) |

**Por qué falla el actual:** mide la amplitud entre extremos de "media oscilación". Con un pulso real, la onda dícrota crea extremos extra, y del lado de baja presión (donde se decide la PAD) la envolvente se deforma. Con un pulso senoidal (el de las pruebas actuales) eso no se ve: por eso las pruebas no lo mostraban.

**El cambio propuesto (simple):**
1. Delimitar cada latido por su máximo sistólico (máximo local con separación ≥ 0,33 s, es decir, hasta 180 lpm) y tomar **una amplitud por latido** = máx − mín de la AC dentro del latido.
2. Descartar un latido cuya amplitud supere 1,6 × la mediana de sus 4 vecinos (artefacto).
3. Mismas razones; PAS/PAD por **interpolación lineal** entre los dos latidos que cruzan la razón (antes: la presión de un solo latido, ±1,5 mmHg a 3 mmHg/s).
4. Se hace **al terminar el desinflado**, sobre el registro del desinflado guardado en RAM: DC + AC int16 a 50 Hz = ~10 KB para 50 s (24 KB el peor caso de 120 s). Hoy el firmware **no** lo guarda en RAM: guarda la envolvente (400 entradas) y el crudo va a la SD.

La variante guiada por el ECG (latidos delimitados por las R) dio lo mismo sin artefactos, pero peor con artefacto a 110 lpm: no conviene acoplar la presión al ECG.

### Experimento de FC (`fc_detectores.js`)
Mismos escenarios sintéticos de `tests/test_ecg_analysis.c`:

| Escenario | Actual (C) | Pan-Tompkins (JS del Nodo) | Plantilla simple |
|---|---|---|---|
| Limpio 75 lpm | 75 | 75 | 75 |
| Ruido σ 300 | 75 | 74 | — |
| Saltos de electrodo cada 4 s | 75 | 75 | — |
| Saltos cada 1 s (movimiento continuo) | **147** | **139** | **15** |
| Taquicardia 180 / bradicardia 40 | 181 / 40 | 181 / 40 | 181 / — |

Ningún detector "simple" resuelve el movimiento continuo; cambiar de detector no mejora nada y la plantilla lo empeora. La protección que existe (taquicardia sostenida 30 s antes de alarmar) es lo razonable sin acelerómetro.

### Orden recomendado
1. **Probar la amplitud por latido sobre ciclos REALES** antes de tocar el firmware: el navegador ya tiene el crudo de cada ciclo y su estimación local; se agrega la variante nueva al lado y se compara con el Holter y entre lecturas repetidas de la misma persona.
2. Si los datos reales confirman lo del sintético, portarla a C (`nibp_algo.c`, ~10–24 KB de RAM, unos ms de CPU por ciclo).
3. VT-08: ajustar las razones con un tensiómetro validado.
4. FC: sin cambios hasta tener el IMU.

Referencia: Chandrasekhar A. et al., *Formulas to Explain Popular Oscillometric Blood Pressure Estimation Algorithms*, Front. Physiol. 10:1415, 2019.

---

# Análisis anterior (sep. 2026), conservado como contexto

## Veredicto

**Sí, pero con prioridades y con validación primero.**

1. **Presión: invertir.** Es donde más se gana por byte. Conviene un análisis *a posteriori* sobre el desinflado crudo completo:
   - segmentación por latido guiada por el ECG;
   - ajuste de la envolvente;
   - interpolación de los cruces.

   Cuesta **~27 KB**. Ataca las tres fuentes de error que hoy no se controlan: cuantización por latido, artefactos y desfase del filtro causal.
2. **FC: invertir poco.** Basta un detector Pan-Tompkins completo más un segundo detector independiente que vote (índice de calidad bSQI). Cuesta **~3 KB**. En reposo la FC ya es buena; la mejora está en caminata y con artefactos, donde hoy nacen las falsas alarmas.
3. **La RAM no es lo que limita la exactitud.** Lo que la limita es:
   - **(a)** las razones PAS/PAD, que solo se calibran contra un tensiómetro (VT-08);
   - **(b)** los artefactos de movimiento;
   - **(c)** la evidencia de validación.

   Sin un banco de pruebas con señales de referencia, cambiar el método es apostar. Primero va el arnés de validación en el PC, después el cambio en el firmware.

Total: ~30 KB, de ~40 % a **~55 % de RAM estática**. Sigue quedando margen holgado para pilas y heap.

## 1. Frecuencia cardíaca

### Qué hace hoy (`ecg_analysis.c`)
- **Rama de detección** de 7–25 Hz: notch 50/100 Hz, pasaaltos de 7 Hz y FIR de 25 Hz.
- **Detector** por pico de |derivada|:
  - umbral = máx(40 % del pico medio de los QRS, 8 × nivel de ruido entre latidos, piso absoluto);
  - refractario de 200 ms;
  - si pasan 2 s sin latido, el umbral se divide por 2.
- **FC** = 60·fs / mediana de los últimos 5 R-R. Se descartan los R-R fuera de 0,6–1,6 × la mediana.
- **Alarmas** por latidos consecutivos (30 s de taquicardia, 10 s de bradicardia).
- **Calidad** (0x12) por la razón pico de QRS / ruido.
- **Huella:** unos cientos de bytes.

**Fortalezas:** simple, sin retardo relevante, y la mediana de 5 R-R ya filtra latidos espurios aislados.

**Debilidades:**
- una sola característica (la pendiente): un artefacto de movimiento con pendiente alta se cuenta como latido, y uno de baja amplitud se pierde;
- no hay búsqueda hacia atrás real (solo se baja el umbral);
- no se distingue la onda T en ritmos rápidos;
- no hay medida de acuerdo que diga "esta FC no es confiable" antes de que se dispare una alarma.

### Qué conviene hacer (~3 KB)
1. **Pan-Tompkins completo** (Pan & Tompkins, 1985):
   - cadena: pasa-banda 5–15 Hz → derivada → cuadrado → integración de 150 ms;
   - umbrales adaptativos de señal y ruido, *searchback* a medio umbral tras 1,66 × R-R medio y descarte de T por pendiente;
   - es el método de referencia: en MIT-BIH los autores informan ~99,3 % de sensibilidad;
   - ya está escrito y probado en JavaScript en el Nodo (`QrsDetector` de `holter_db.js`), así que portarlo a C es directo;
   - cuesta < 1 KB.
2. **Segundo detector y acuerdo (bSQI**, Li, Mark y Clifford, 2008):
   - se corren en paralelo el detector actual y Pan-Tompkins;
   - en ventanas de 10 s se calcula la fracción de latidos en que coinciden (±150 ms);
   - con acuerdo < 0,8 la FC se marca como no confiable: no alimenta las alarmas 0x01/0x02 y alimenta 0x12;
   - cuesta ~1 KB (dos listas de 30 latidos);
   - reemplaza con ventaja la métrica actual de 0x12, porque mide desacuerdo de detección y no solo energía.
3. **Plantilla de QRS** (~250 ms = 63 muestras, promedio adaptativo):
   - cada candidato se correlaciona con la plantilla, y una correlación < 0,7 descarta artefactos y marca latidos ectópicos;
   - cuesta ~0,5 KB;
   - mejora además la ubicación de la R (alineación por correlación en vez del pico de la derivada).

### Cómo validarlo antes de flashear
Hay que pasar el **código C real** por un arnés en el PC, como el de `tests/test_ecg_analysis.c`, con señales de referencia:

- **MIT-BIH Arrhythmia** remuestreada a 250 Hz;
- **NSTDB** (MIT-BIH Noise Stress Test), con ruido de electrodo y de movimiento a SNR de 24 a −6 dB.

Se mide sensibilidad, valor predictivo positivo y error de FC por registro, y luego se comparan el detector actual, Pan-Tompkins y la combinación con bSQI. Además, el Nodo ya guarda el ECG crudo de cada sesión real (`Exportar .BIN`), así que los registros propios con caminata sirven para lo mismo.

## 2. Presión arterial

### Qué hace hoy (`nibp_algo.c`)
- **Durante el desinflado** (3 mmHg/s):
  - la AC pasa por un IIR causal de 1.er orden de 0,5–5 Hz;
  - se toman los extremos locales y cada media oscilación da una amplitud;
  - esa amplitud se asocia a la presión de manga, suavizada a 0,3 Hz;
  - se guardan hasta 400 entradas (1,6 KB).
- **Resultado:** PAM = presión en la amplitud máxima, PAS = primer cruce del 70 % antes del máximo, PAD = primer cruce del 65 % después (Angyal).
- **Plausibilidad:** mínimo de latidos, puntos a cada lado, orden PAD < PAM < PAS y presión de pulso.

### Fuentes de error, de mayor a menor
1. **Razones fijas** (0,70/0,65). Son la mayor fuente de sesgo:
   - las razones características reales dependen de la PAM, la presión de pulso y la rigidez arterial (ver la revisión de Forouzanfar et al., 2015);
   - **no se arregla con RAM**: hace falta VT-08 contra un tensiómetro (ISO 81060-2 pide ≥ 85 sujetos con 3 lecturas cada uno);
   - lo realista para el proyecto es estimar el sesgo con ~20–30 pares propios y ajustar las razones.
2. **Cuantización por latido.**
   - A 3 mmHg/s y 60 lpm hay ~3 mmHg entre latidos, y el resultado toma la presión de **un** punto de la envolvente.
   - Error de ±1,5 mmHg por discretización, más el ruido de ese único punto.
   - En la simulación a 3 mmHg/s (`test_rate3`), la PAM sale 0–8 mmHg alta según la FC (50–90 lpm), mientras PAS/PAD quedan en ±5 mmHg: el punto 1 de "Qué conviene hacer" ataca justamente esto.
3. **Artefactos.** Un movimiento durante el desinflado produce una "oscilación" grande que puede pasar por el máximo y mover la PAM decenas de mmHg. Hoy solo lo atrapan los chequeos de plausibilidad.
4. **Desfase del filtro causal.**
   - El IIR de 1.er orden retrasa la AC frente a la presión suavizada; la presión además lleva su propio pasabajos de 0,3 Hz.
   - Retrasos distintos sobre una rampa de 3 mmHg/s dan un sesgo sistemático de ~0,6–1,2 mmHg.
5. **Extremos de media oscilación.**
   - Medir de un extremo al siguiente mezcla la subida sistólica con la bajada diastólica.
   - Con ruido, el detector de extremos encuentra extremos falsos (para eso existe `NIBP_ENV_SMOOTH_N`).

### Qué conviene hacer (~27 KB)
1. **Guardar el desinflado crudo completo en RAM:**
   - DC y AC en int16 a 50 Hz, hasta 120 s, son 24 KB;
   - la estimación pasa a ser *a posteriori* al terminar el desinflado (unos ms de CPU con el hilo NIBP ocioso);
   - con todo el registro se puede filtrar en **fase cero** (ida y vuelta), lo que elimina la fuente 4.
2. **Segmentar cada pulso con el ECG.** Es la gran ventaja de este equipo frente a un tensiómetro común.
   - El ECG y la presión comparten la base de tiempo (`idx0`) y el detector de R ya entrega cada latido.
   - Para cada R se toma la ventana [R + 80 ms, R + 650 ms] y se mide la amplitud pico a pico **de ese pulso**: una amplitud por latido real, sin extremos falsos.
   - Se rechazan los latidos con R-R a más de 20 % de la mediana, los de forma poco correlacionada con sus vecinos y los que coinciden con saturación de la AC.
   - Ataca las fuentes 3 y 5.
   - Tabla de ~150 latidos × (presión, amplitud, calidad) ≈ 2 KB.
3. **Modelo de la envolvente:**
   - se ajusta una gaussiana asimétrica (o el polinomio de 6.º orden del método de Yang que el informe propone para el análisis offline) a los pares (P, A) válidos;
   - PAM = máximo del modelo, con resolución bajo el latido; PAS/PAD = cruces de las razones **interpolados** sobre el modelo;
   - ataca la fuente 2 y el ruido de un único punto;
   - Gauss-Newton sobre ≤ 150 puntos: < 1 KB y < 10 ms.
4. **Índice de calidad de la lectura:**
   - se calcula de latidos válidos, fracción rechazada, R² del ajuste y acuerdo con un estimador alternativo (puntos de máxima pendiente de la envolvente);
   - se guarda en la SD y se publica; con calidad baja la lectura se declara inválida en vez de dar un número dudoso.
5. **Razones calibrables por PAM.**
   - Se dejan como tabla (p. ej., 3 puntos de PAM) para que VT-08 pueda ajustarlas sin tocar código.
   - Mientras no haya datos, se usan las actuales.

### Cómo validarlo
- **Desinflados sintéticos con envolvente conocida.** El arnés `tests/test_nibp_algo.c` ya existe; se agregan artefactos y FC variable.
- **Registros reales del propio equipo.** La SD ya graba el DC y la AC crudos del ciclo completo, y ahora también el inflado. El navegador del cuidador tiene el mismo crudo y ya calcula una estimación local con el método actual (`analyzeCycle` en `holter_db.js`). Los métodos nuevos se pueden **prototipar sobre registros reales en JavaScript o Python sin reflashear**, comparar contra el Holter y recién entonces portar a C.
- **VT-08 contra tensiómetro:** registrar los dos estimadores (actual y nuevo) en paralelo en cada medición, el segundo como otro evento NIBP con un código distinto (el campo `code` del evento hoy no se usa).

## 3. Resumen de costos

| Mejora | RAM | CPU | Ganancia esperada | Riesgo |
|---|---:|---|---|---|
| Pan-Tompkins completo | < 1 KB | ~50 operaciones por muestra a 250 Hz | Menos latidos perdidos o espurios con artefactos | Bajo (ya probado en JS) |
| bSQI (dos detectores) | ~1 KB | despreciable | Menos falsas alarmas de FC; 0x12 más significativa | Bajo |
| Plantilla de QRS | ~0,5 KB | ~63 MAC por candidato | Rechazo de artefactos y ectópicos | Bajo |
| Desinflado crudo en RAM + fase cero | 24 KB | ms, una vez por ciclo | Sin desfase sistemático | Bajo |
| Pulsos segmentados por ECG | ~2 KB | despreciable | Robustez ante artefactos: **la mayor ganancia** | Medio (depende de la calidad del ECG; sin ECG, vuelve al método actual) |
| Ajuste de envolvente + interpolación | < 1 KB | < 10 ms por ciclo | Elimina la cuantización por latido | Bajo |
| Razones por tabla calibrada | — | — | Elimina el sesgo dominante, **solo con VT-08** | Depende de los datos |

**Orden recomendado:**

1. arnés de validación;
2. presión (puntos 1 a 3);
3. bSQI;
4. Pan-Tompkins en C;
5. razones calibradas tras VT-08.

## Referencias
- Pan J., Tompkins W. J. *A real-time QRS detection algorithm.* IEEE Trans. Biomed. Eng. 32(3), 1985.
- Li Q., Mark R. G., Clifford G. D. *Robust heart rate estimation from multiple asynchronous noisy sources using signal quality indices and a Kalman filter.* Physiol. Meas. 29, 2008.
- Forouzanfar M. et al. *Oscillometric blood pressure estimation: past, present, and future.* IEEE Rev. Biomed. Eng. 8, 2015.
- ISO 81060-2: *Non-invasive sphygmomanometers — Clinical investigation of intermittent automated measurement type.*
- Moody G. B., Mark R. G. *The impact of the MIT-BIH Arrhythmia Database.* IEEE Eng. Med. Biol. 20(3), 2001 (MIT-BIH y NSTDB en PhysioNet).
