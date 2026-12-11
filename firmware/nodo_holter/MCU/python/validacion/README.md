# Validación cuantitativa — pipeline de análisis

Analiza una sesión de 15 min (5 reposo + 5 ejercicio + 5 golpes) grabada con el **build de prueba** (`holter_test.conf`) según `PROTOCOLO_VALIDACION.md`.
El resultado es una tabla (`resumen.md`) y una figura por prueba. Requiere Python 3 con `numpy`, `scipy` y
`matplotlib` (`pip install numpy scipy matplotlib`; para las pruebas, también `pytest`).

## Uso

```
python informe.py --bin S.BIN --nodo logs/nodo.log --nav prueba_nav.csv --out resultados/
```

| Entrada | De dónde sale |
|---|---|
| `--bin` | El .BIN de la sesión, desde la microSD o con «Exportar .BIN» en el dashboard (son idénticos) |
| `--nodo` | El serial del Nodo grabado durante la sesión con `python/log_serial.py COMx` (líneas `R,...`) |
| `--nav` | El CSV del navegador: botón «Descargar CSV de prueba» del dashboard abierto con `?test=1` |

Sin `--nodo`/`--nav` se analizan solo el ECG, la presión y el sistema. Un .BIN sin la marca del build de prueba se
rechaza. Con `--permitir-produccion` se analiza igual, pero sin RAM ni latencia de la SD.

Para ver el informe sin hardware, con una sesión sintética de resultados conocidos:

```
python sintetico.py demo/
python informe.py --bin demo/S.BIN --nodo demo/nodo.log --nav demo/nav.csv --out demo/res
```

## Salida

| Archivo | Contenido |
|---|---|
| `resumen.md` | Una tabla con todas las cifras y sus criterios |
| `0_cronograma.png` | El cronograma de la sesión (leyenda común) |
| `1_ecg_snr.png` + `ecg_snr.csv` | SNR por ventana de 30 s (todas, con la columna `presion`) y mediana por condición, también sin/con presión |
| `2_presion.png` + `presion_ciclos.csv` | Cada ciclo contra la rampa de 3,0 mmHg/s, e_r, σ_r y ruido de piso |
| `3_sistema.png` + `sistema.csv` | RAM ocupada y latencia máxima de escritura de la SD |
| `4_ble.png` + `paquetes.csv` | Paquetes perdidos por minuto y latencia por tramo |

## Módulos

| Archivo | Qué hace |
|---|---|
| `holter_bin.py` | .BIN → arrays (CRC con `read_holter.py`); escritor para las pruebas |
| `sesion.py` | Cronograma del protocolo y ventanas (**cambiar aquí si cambia el protocolo**). `TEST_PERIOD_S` debe coincidir con `HOLTER_TEST_NIBP_PERIOD_S`: si el .BIN trae otro periodo, el informe avisa |
| `ecg_snr.py` | Pasabanda 0,5–40 Hz, detector de Pan-Tompkins y SNR por plantilla/residuo |
| `presion.py` | Ciclos, ventana W, tasa media, tasa local de 2 s y ruido del auto-cero |
| `sistema.py` | Eventos 18 (RAM y SD) |
| `ble.py` | Entrega por tramo, envolvente inferior (latencia MCU→Nodo) y sincronía por pings |
| `graficos.py`, `informe.py` | Figuras y tabla |
| `sintetico.py`, `test_validacion.py` | Sesión sintética y pruebas: `python -m pytest -q` |
