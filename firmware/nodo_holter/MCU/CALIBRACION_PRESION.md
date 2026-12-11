# Calibración de la presión y control del ciclo (estado actual)

## 1. Recta del sensor (ruta DC)

Medición de banco, 9 escalones de 0 a 250 mmHg, **sin manómetro de referencia**:

| escalón | DC [mV] | σ [mV] | AC [mV] | fuga [mmHg/s] |
|---:|---:|---:|---:|---:|
| 0 (cero) | 190,8 | 0,88 | 1297,1 | -0,05 |
| 20 | 301,1 | 1,01 | 1296,1 | -0,09 |
| 50 | 544,5 | 1,84 | 1293,7 | -0,02 |
| 80 | 794,8 | 0,91 | 1294,3 | -0,20 |
| 100 | 956,6 | 1,78 | 1294,3 | -0,19 |
| 130 | 1211,9 | 1,66 | 1295,8 | -0,26 |
| 160 | 1459,5 | 1,74 | 1295,5 | -0,26 |
| 200 | 1788,0 | 1,43 | 1297,8 | -0,29 |
| 250 | 2211,6 | 1,30 | 1296,5 | -0,09 |

Lo que usa el firmware (`app_config.h`, sección "Calibración de la ruta DC"):

| Parámetro | Valor | De dónde sale |
|---|---|---|
| `NIBP_DC_MV_PER_MMHG` | 8,3333 mV/mmHg | Curva medida. Mínimos cuadrados de 20 a 250 mmHg da 8,31 mV/mmHg (0,3 % de diferencia): la ruta es lineal en todo el rango. |
| `NIBP_DC_ZERO_MV` | 190,8 mV | Cero medido con la manga a la atmósfera. |
| `NIBP_DC_OFFSET_CODE` | 868,4 códigos | 190,8 mV / 0,2197 mV por código (SAADC de 14 bits con fondo de escala de 3,6 V). |
| `NIBP_DC_MMHG_PER_CODE` | 0,02637 mmHg/código | 0,2197 / 8,3333. |
| Ruido | σ 1,4 mV = 0,17 mmHg | Muy por debajo del ±3 mmHg de PRS-3. |

Conversión en el firmware: `mmHg = (código − zero_code) × NIBP_DC_MMHG_PER_CODE`. `zero_code` se **mide en cada ciclo**: es el promedio de 1 s con la válvula abierta, tras 3 s de asentamiento. El cero de la recta (190,8 mV) solo cumple dos funciones:

- centra el **chequeo de salud del cero** (`NIBP_ZERO_CHECK_ENABLED = 1`, ventana ±10 mmHg = ±83 mV): detecta un sensor desconectado, en corto o saturado;
- fija el **disparo del comparador** (abajo).

La expresión anterior del equipo, `(DC − 161,9) / 8,3333`, usaba un cero nominal. Con el cero medido, la manga a la atmósfera marca 0,0 mmHg en vez de 3,5.

### Pendiente: validación con referencia (VT-06)
Falta comparar contra un manómetro de referencia (empalme en T, rampa de 0 a 300 mmHg). Según el equipo, esto **solo agregará un offset**. Procedimiento:

1. Registrar pares (DC en mV, manómetro) a lo largo de la rampa. El log y la SD ya graban el DC crudo de todo el ciclo, incluido el inflado.
2. Ajustar `V = a + b·P`. Si `b` difiere menos de 1 % de 8,3333, se deja la pendiente y se cambia solo `NIBP_DC_ZERO_MV = a`.
3. Recompilar. `NIBP_DC_OFFSET_CODE`, el disparo del COMP (`NIBP_HW_CUT_MMHG`) y el corte por software se recalculan solos: son macros derivadas.
4. Si la pendiente cambiara, se edita `NIBP_DC_MV_PER_MMHG`. El resto también se deriva.

Desde la versión 3 del formato, cada archivo de la SD guarda en su encabezado el cero y la pendiente con que se grabó (`prs_zero_mv_x100`, `prs_mv_per_mmhg_x10000`). El análisis local del Nodo y `read_holter.py` los usan, así que un registro viejo se sigue interpretando bien después de recalibrar.

## 2. Corte por hardware (comparador COMP)

El COMP del nRF52840 mira el mismo pin de la ruta DC (P0.02). Dispara en `V_up = (THUP + 1) / 64 × V_ref`. Con la referencia interna de 2,4 V, que es la más alta disponible, y THUP = 63, el umbral queda en 2400 mV:

- disparo nominal: (2400 − 190,8) / 8,3333 = **265,1 mmHg**;
- rearme (THDOWN = 60): 2287 mV = 251,6 mmHg;
- tolerancia del bandgap ±3 %: el disparo real cae entre 256 y 274 mmHg. VT-19 mide el de cada placa;
- corte por software: 15 mmHg sobre el corte por hardware (~280 mmHg) con 2 muestras seguidas, como respaldo;
- tope del inflado adaptativo: `NIBP_INFLATE_MAX_MMHG = 220`. Un `BUILD_ASSERT` exige ≥ 35 mmHg de margen bajo el corte.

Para cortar por sobre 274 mmHg habría que usar VDD o AREF como referencia. No hace falta: el inflado nunca pasa de 220 mmHg.

## 3. Inflado

El objetivo del primer ciclo es **180 mmHg** (`NIBP_INFLATE_FIRST_TARGET_MMHG`). Después sigue siendo adaptativo: última PAS válida + 30, acotado a [120, 220]. Con 180 mmHg la primera lectura cubre PAS de hasta ~165 mmHg sin caer en "primer latido alto"; si aun así ocurre, el ciclo siguiente (de día, el reintento a los 2 min) sube 40 mmHg.

El perfil de la bomba tiene tres tramos:

1. **Arranque suave:** 30 → 100 % en 16 escalones de 100 ms (1,5 s), como el banco de pruebas, contra el pico de corriente del motor (VT-20 midió 1,93 A en vacío con arranque directo). Con un arranque más corto (0,35 s) el pico puede llevar al boost de 6 V a su límite de corriente.
2. **Régimen al 100 %:** inflado rápido (el banco usa 80 %).
3. **Aproximación:** en los últimos 15 mmHg antes del corte, el duty baja linealmente hasta 65 % y nunca vuelve a subir. Si la presión no sube 1 mmHg en 1 s, la bomba vuelve al 100 % hasta el corte (con mucha contrapresión y poco duty la bomba puede detenerse). La bomba se corta 2 mmHg antes del objetivo.

Portadoras PWM (periféricos separados): bomba en PWM0 a **100 Hz** (`NIBP_PUMP_PWM_HZ`) y válvula en PWM2 a **10 Hz** (`NIBP_VALVE_PWM_HZ`), como el banco. El banco usa 20 kHz para la bomba con su propia etapa de compuerta; subirla a 20 kHz solo si la placa tiene un driver de compuerta equivalente.

El inflado también se graba crudo en la SD.

## 4. Desinflado (meta 3 mmHg/s)

Controlador puro en `nibp_algo.c` (`nibp_defl_update`), probado en el PC con un modelo de manga y válvula (`tests/test_nibp_algo.c`).

- **Medición.** Regresión lineal de 2 s sobre la presión suavizada (pasabajos de 0,3 Hz, el mismo eje de la envolvente), recalculada cada 200 ms. Da la tasa *r* y la presión actual *P^* (valor de la recta en la última muestra), con las oscilaciones del pulso promediadas. En régimen el pasabajos no cambia la tasa; *P^* queda ~1,6 mmHg atrasada a 3 mmHg/s, sin efecto práctico en `duty0(P)`.
- **Ley PI, sin D, sobre el error de tasa** `e_r = r − r_ref`:
  `duty = duty0(P^) + Kp·e_r + Ki·∫e_r dt`, con **Kp = 2 %/(mmHg/s)** y **Ki = 4 %/mmHg**.
  La integral se calcula exactamente como `P_ref(t) − P^`, donde `P_ref` es una rampa de referencia que baja a `r_ref`. No acumula ruido de la tasa, y corrige el desvío acumulado de presión. Por eso la tasa media queda en 3 mmHg/s aunque la tabla `duty0(P)` esté mal calibrada (`NIBP_DEFLATE_RATE_TARGET`, admitida entre 2 y 4).
- **Transición suave** inflado → retención → desinflado:
  - la válvula sale sellada (98 %) y su duty cambia a lo sumo 15 %/s;
  - `r_ref` sube de 0 a 3 mmHg/s en 3 s;
  - no hay escalón de caudal ni sobrepaso de la tasa.
- **Anti-windup:** el término I se limita a ±40 % (±10 mmHg de desvío) y se congela solo con el comando saturado en [5, 98] %.

Simulación con un modelo de válvula (caudal ∝ fracción abierta × √P, τ = 150 ms), pulso de 1,5 mmHg y ruido σ = 0,17 mmHg, de 180 a 40 mmHg (`tests/test_nibp_algo.c`):

| Sensibilidad de la válvula frente a `duty0` | Tasa media real | rms de la tasa estimada | Máx. en los primeros 6 s | 180 → 40 mmHg |
|---|---:|---:|---:|---:|
| 0,5× | 2,92 mmHg/s | 0,11 | 2,50 | 51 s |
| 1× | 2,97 mmHg/s | 0,16 | 3,01 | 49 s |
| 2× | 2,99 mmHg/s | 0,99 | 3,16 | 48 s |

Desde 220 mmHg (tope del inflado adaptativo): tasa media 2,98 mmHg/s. Con la válvula 2× más sensible que la tabla la tasa media sigue bien, pero la estimada oscila más (rms 0,99): es el caso que VT-07 debe descartar.

La tabla de arriba es la de la válvula a 100 Hz. Con la válvula a **10 Hz** (actual), la planta sale del banco de pruebas (30 % de apertura desinfla a 2 mmHg/s desde 160 mmHg) y la tabla `duty0(P)` es `{40: 20, 100: 45, 160: 57, 250: 65}` % sellado:

| Válvula frente a lo supuesto | Tasa media real | rms de la tasa estimada | Máx. en los primeros 6 s | 180 → 40 mmHg |
|---|---:|---:|---:|---:|
| 0,75× | 2,87 mmHg/s | 0,17 | 2,58 | 52 s |
| 1× | 2,98 mmHg/s | 0,08 | 2,97 | 49 s |
| 2× | 3,10 mmHg/s | 0,12 | 4,09 | 46 s |

Con 0,5× la válvula ni abierta del todo alcanza 3 mmHg/s bajo ~100 mmHg: es un límite físico de la planta, no del lazo.

**Efecto en la estimación.** A 3 mmHg/s hay menos latidos por mmHg que a 2,5 (~3 mmHg entre latidos a 60 lpm). Con el mismo método, la simulación de `test_rate3` da PAS/PAD dentro de ±5 mmHg a 50, 70 y 90 lpm (59–104 puntos de envolvente). La PAM, en cambio, sale 0–8 mmHg alta según la FC (92,8 / 97,5 / 101,2 contra 93): la PAM se toma de **un** punto de la envolvente (el de amplitud máxima), y es lo que más mejora con el ajuste de un modelo a la envolvente propuesto en `ANALISIS_METODOS.md`.

Si VT-07 muestra oscilación de la tasa, la válvula es más sensible que la tabla. En ese caso se ajusta `NIBP_DEFLATE_DUTY0_TABLE` (sube la ganancia efectiva) o se baja `NIBP_DEFLATE_KI`.

## 5. Pendiente de banco

| Ensayo | Qué fija |
|---|---|
| VT-06 con manómetro | `NIBP_DC_ZERO_MV` (offset) y confirma la pendiente |
| VT-19 | disparo real del COMP en cada placa |
| VT-20 | `NIBP_PUMP_START_DUTY_PCT` (pico de arranque < 1,5 A) |
| VT-07 | `NIBP_PUMP_APPROACH_DUTY_PCT` (que la bomba no se detenga), tabla `duty0(P)` a 10 Hz, Kp/Ki con la válvula real a 3 mmHg/s, tiempo de inflado hasta 180 mmHg, que el rizado de 10 Hz no afecte la envolvente |
| VT-08 | razones PAS/PAD contra un tensiómetro (ver `ANALISIS_METODOS.md`) |
