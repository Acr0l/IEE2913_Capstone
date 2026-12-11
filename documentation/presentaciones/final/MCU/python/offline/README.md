# Procesamiento offline (PC)

Analiza una sesión completa del Holter a partir del `.BIN`, sea el de la microSD o el que exporta el navegador
(«Exportar .BIN»): tienen el mismo formato. Cubre OFF-1 a OFF-6 del informe. Corre en el PC, nunca en el equipo.

Requiere Python 3.9+ con `numpy`, `scipy`, `scikit-learn`, `matplotlib` y `joblib`:

```
pip install numpy scipy scikit-learn matplotlib joblib
```

La CNN necesita además PyTorch (`pip install torch`). Sin PyTorch el resto funciona igual, con Pan-Tompkins como
detector. Todos los comandos se corren desde `MCU/python`.

## Uso

```
python -m offline analizar 26103001.BIN --out informe/                                  # sin modelos entrenados
python -m offline analizar 26103001.BIN --out informe/ --calidad calidad.joblib --cnn cnn.pt
```

Salida en `informe/`:

| Archivo | Contenido |
|---|---|
| `informe.html` | Informe completo, con las figuras incrustadas (se puede enviar como un solo archivo) |
| `resumen.json` | FC (media, máx., mín.), tiempo por grado de calidad, concordancia con el Holter, presión por ciclo, avisos |
| `ventanas.csv` | Una fila por ventana de 10 s: grado, puntaje, motivo, las 8 características de calidad y la FC |
| `latidos.csv` | Una fila por latido: muestra, hora, RR y FC |
| `presion.csv` | Una fila por ciclo: PAS/PAM/PAD por Yang (con y sin ajuste), pulsos, tasa de desinflado y el resultado del Holter |
| `figuras/` | Vista general, ejemplo de cada grado de calidad, histograma de FC y un gráfico por ciclo |

`--ganancia-ecg` (antes del subcomando) es la ganancia del AD8232 con que se grabó la sesión (1100 por defecto). Solo
cambia la escala en mV, no las detecciones.

## Cadena de procesamiento

| Etapa | Método | Módulo |
|---|---|---|
| Lectura | CRC por trama (`read_holter.py`), ECG en una grilla de 250 Hz con huecos en NaN; ciclos de presión con el cero de cada ciclo (sus primeras 50 muestras son el auto-cero del firmware) | `datos.py` |
| Filtro de ECG | Butterworth pasa-banda de 5.º orden, 0,5–40 Hz, ida y vuelta (fase cero), por tramos sin huecos | `ecg.py` |
| Calidad | Ventanas de 10 s, 8 características (curtosis, asimetría, potencia del QRS, línea base, alta frecuencia, acuerdo entre dos detectores, correlación con la plantilla, variación de RR). Isolation Forest (2000 árboles, 5 % de anomalías) y umbrales T1/T2 para bueno / aceptable / inaceptable (Xu et al. 2021). Antes del modelo, reglas duras: más de 2 s sin señal, con electrodo suelto o saturada, o menos de 2 latidos → inaceptable | `calidad.py` |
| Ondas R | CNN 1D encoder-decoder con verificación de pares a menos de 300 ms (Zahid et al. 2022) si hay modelo entrenado; si no, Pan-Tompkins. Solo en ventanas buenas o aceptables | `cnn.py`, `ecg.py` |
| FC | RR entre latidos consecutivos de ventanas utilizables, de 25 a 220 lpm, y a menos de 30 % de la mediana de sus 9 vecinos. Máx./mín. sobre medianas de 1 min | `ecg.py` |
| Presión | Butterworth de 1.er orden, 0,5–5 Hz, ida y vuelta; pulsos de pie a pie; polinomio de 6.º orden; PAM en el máximo, PAS al 0,5 y PAD al 0,7 (Yang et al. 2017). También sin ajuste. El resultado del Holter (su método, 0,70 / 0,65) se muestra al lado, sin mezclarlos | `presion_yang.py` |

El IMU no existe en el hardware, así que no hay filtro LMS de movimiento (Beach et al.).

## Modelos que hay que entrenar con datos del equipo

Ni el Isolation Forest ni la CNN traen nada entrenado. Sin modelo de calidad, `analizar` entrena el Isolation
Forest con la misma sesión y usa umbrales T1/T2 **provisorios**; el informe lo advierte.

### 1. Calidad: T1 y T2

```
python -m offline etiquetar-calidad A.BIN --out etiq_a/ --n 200
```

Genera `etiq_a/calidad.csv`, con la columna `etiqueta` vacía, y hojas PNG de 12 ventanas. Las ventanas se reparten
por puntaje para que aparezcan los tres grados. Se etiqueta mirando las hojas:

- **B, bueno:** P, QRS y T claras.
- **A, aceptable:** ruido visible, pero se reconocen todos los QRS.
- **I, inaceptable:** algún QRS no se reconoce, o hay más de 2 s sin señal.

```
python -m offline entrenar-calidad A.BIN B.BIN C.BIN --etiquetas etiq_a/calidad.csv etiq_b/calidad.csv --out calidad.joblib
```

Entrena el bosque con todas las ventanas, sin etiquetar, de todas las sesiones. Después elige T1 y T2 con las
ventanas etiquetadas (máxima exactitud balanceada) e imprime la matriz de confusión.

### 2. CNN: ondas R revisadas

```
python -m offline etiquetar-picos A.BIN --out etiq_a/
```

Genera `etiq_a/picos.csv` con las R de Pan-Tompkins y las que marcó el Holter:

- **`ok`:** las dos fuentes coinciden a ±50 ms.
- **`revisar`:** solo una fuente la vio.

Las ventanas con algo por revisar salen en hojas PNG. Para cada `revisar` se pone `ok` o `no`, y una R que ninguno vio
se agrega como fila nueva con `ok`. Al entrenar, una ventana con algún `revisar` pendiente se ignora entera.

```
python -m offline entrenar-cnn --par A.BIN etiq_a/picos.csv --par B.BIN etiq_b/picos.csv \
                               --validacion C.BIN etiq_c/picos.csv --calidad-csv etiq_a/calidad.csv --out cnn.pt
```

Entrena 50 épocas, con lotes de 64, Adam (lr 1e-3), entropía cruzada binaria y una copia con ruido por ventana
(`--aumento`). Cada 5 épocas informa sensibilidad, VPP y F1 sobre la validación, con ±75 ms de tolerancia. La sesión
de validación tiene que ser de otra persona o de otro día, no una de las de entrenamiento.

`--npz archivo.npz` agrega otra fuente: un `.npz` con `ecg` (mV), `fs` y `picos`. Se remuestrea a 250 Hz.

Diferencias con el artículo:

- 250 Hz en vez de 400 Hz, y ventanas de 20,48 s.
- Unos 48 mil parámetros en vez de 38 209, porque el artículo no detalla el decoder.
- El sesgo de salida parte en la proporción de muestras R. Sin eso, con pocos datos la red tarda unas 40 épocas en
  dejar de predecir todo 0.

## Sin el equipo

```
python -m offline sintetico demo/S.BIN --min 20      # sesión con verdad conocida (demo/S_verdad.json)
python -m offline analizar demo/S.BIN --out demo/informe
python -m pytest offline -q                         # 13 pruebas (2 se saltan sin PyTorch)
```

La sesión sintética trae ruido muscular, artefactos de movimiento, 30 s de electrodo suelto y un bloque perdido. Tiene
dos ciclos de presión con envolvente conocida (cruce de 0,5 a 125 mmHg, máximo a 95 y cruce de 0,7 a 78) y un ciclo
abortado. Una sesión de 3 h se procesa en unos 13 s; una de 24 h, en unos 2 min.

## Traductor

`python traductor_bin.py S.BIN` sigue funcionando igual. Además acepta:

- `--formato csv|json`;
- `--solo presion eventos`;
- `--desde 10:15 --hasta 10:45`, en hora del RTC o en segundos desde el inicio.

Muestra la presión en mmHg con el cero de cada ciclo y numera los ciclos.
