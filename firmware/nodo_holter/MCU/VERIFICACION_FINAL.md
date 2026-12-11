# Paso 16 - Verificación integrada final (MCU + Nodo)

Esto es un **procedimiento de ensayo**: ninguno de estos puntos se puede aprobar sin el equipo real. Las
herramientas de `python/` solo procesan lo que el firmware dejó en la SD; no sustituyen el ensayo.

## 0. Antes de partir

- Build de producción, **sin** overlays ni fragmentos opcionales (ver README_PROGRAMACION.md, «Configuración de producción»).
  `CONFIG_HOLTER_ENABLE_NIBP=y` y `CONFIG_HOLTER_ENABLE_SD=y` vienen por defecto.
- CMake exige `nibp_algo.c`, `nibp_sched.c` y `nibp_health.c` (pasos 7, 10 y 11) además de las funciones de corte de
  `nibp_hw` (pasos 5 y 6). Si el build se detiene con «Falta nibp_*.c», faltan esos archivos en la carpeta.
- Calibraciones hechas **en esta placa**: divisor de batería (VT-22), recta de presión (VT-06) y corte del COMP (§4.10).

## 1. RAM estática real (esperada ≈ 38 %)

```
west build -b promicro_nrf52840/nrf52840/uf2 . -p -- -DDTC_OVERLAY_FILE="promicro_nrf52840.overlay;usb_console.overlay" -DEXTRA_CONF_FILE=promicro_nrf52840_uf2.conf
west build -t ram_report        # reparto por archivo/símbolo
```

Anotar el `RAM:` del resumen final del link (`Memory region  Used Size  Region Size  %age Used`). Criterio: ≈ 38 %
con SD y presión activas; si sale muy distinto, revisar `CONFIG_FS_FATFS_*`, la cola de la SD y `CONFIG_HEAP_MEM_POOL_SIZE`.
No usar un build con `diag.conf`: el 98 % que citaba el informe era de uno de diagnóstico.

## 2. VT-17 - 24 h con 40 ciclos (y perfil de consumo de VT-09)

1. Pack cargado al 100 %, sesión iniciada por BLE desde el Nodo, microSD con ≥ 60 MB libres, manga en un voluntario o
   simulador, equipo con sus cables y carcasa finales.
2. Dejar correr **hasta el apagado seguro a 6,0 V** (necesario para medir la autonomía; ≥ 28,8 h).
3. Sacar la tarjeta y evaluar:

```
cd python
python verify_session.py 26101701.BIN            # criterios de VT-17
python read_holter.py 26101701.BIN --events      # detalle: CRC, huecos, eventos
```

`verify_session.py` evalúa integridad, duración ≥ 24 h, ≥ 70 % de ciclos válidos sobre 40 slots, ≥ 20 diurnos y ≥ 7
nocturnos válidos, y autonomía. Si la sesión no llegó al apagado seguro, la autonomía sale **no evaluable** (solo se
extrapola) y la verificación queda incompleta.

## 3. Tabla XXXIV (presupuesto de energía)

Con la duración de ciclo que imprime `verify_session.py` y las corrientes **medidas** de cada bloque:

```
cp python/energy_params.example.json mis_medidas.json     # completar los null
python python/energy_budget.py mis_medidas.json --cycle-s <media> --battery-wh <Wh útiles>
```

La plantilla solo trae la válvula (3,09 V, 126 mA → ≈ 0,26 Wh/día con 60 s × 40 ciclos, frente a los 3,21 Wh/día de la
tabla anterior). Faltan, y hay que medir: bomba con la manga conectada (la de vacío, 161 mA, subestima), sensor de
presión siempre energizado, MCU/BLE/ECG y microSD.

## 4. VT-23 - masa

Pesar el equipo completo (con pack, manga y carcasa) y comparar con el requisito de masa del informe. Se mide en balanza;
no hay nada en el firmware que lo verifique.

## 5. Nodo

Durante el ensayo de §2, mirar el dashboard en cada fase de un ciclo: «midiendo…» mientras el bit 6 está activo, `--`
mientras SBP/DBP/PAM llegan como NaN, valor y hora de la última lectura válida al terminar un ciclo válido (bit 7), y que
una falla o un abort no deje «midiendo…» pegado.

## Registro del ensayo (completar)

| Ítem | Criterio | Medido | Resultado |
|---|---|---|---|
| RAM estática | ≈ 38 % | | |
| VT-17 ciclos válidos | ≥ 70 % de 40 | | |
| VT-17 diurnos / nocturnos válidos | ≥ 20 / ≥ 7 | | |
| VT-17 autonomía | ≥ 28,8 h | | |
| VT-09 Tabla XXXIV recalculada | total Wh/día | | |
| VT-23 masa | requisito del informe | | |

## Añadidos tras la revisión del 20-10-2026 (a ensayar con el equipo)
- **Alarma 0x12 por ruido:** con el paciente simulado/maniquí, inducir ruido (mover electrodos, acercar un cargador, golpear el cable) y confirmar que sube en ~5 s y se retira ~2 s después de volver a señal limpia; ajustar `ECG_Q_SNR_MIN` con capturas reales (VT-01..05). Con ECG limpio no debe aparecer.
- **Dashboard:** la traza debe mostrar ondas P y T (rama 0,5-40 Hz) y no pegarse al borde al respirar.
- **Huecos:** provocar coexistencia WiFi/BLE (varios clientes en el AP) y comprobar que el dashboard corta la línea en vez de unir la traza.
- **Log de arranque del ciclo NIBP:** no debe aparecer `el canal GPIOTE 7 ya está en uso`.
- **Presión:** durante la medición el dashboard dice «Midiendo presión…»; al terminar, «Última lectura válida: hh:mm» o «fallida».
- **Alarmas:** tras confirmar una alarma sostenida (p. ej. batería baja) el dashboard debe decir «Confirmada, sigue activa».
- **Detener durante los 2 s de estabilización:** debe aceptarse.

## Calibración de presión, control del ciclo, SD e histórico (ver los documentos de cada tema)
- **VT-06 con manómetro de referencia** (CALIBRACION_PRESION.md §1): confirmar la pendiente de 8,3333 mV/mmHg y fijar
  `NIBP_DC_ZERO_MV` (offset). Hasta entonces la recta es la medida sin referencia.
- **VT-19:** disparo real del COMP (nominal 265 mmHg, 2400 mV en P0.02; 256-274 mmHg por la tolerancia del bandgap).
- **VT-07:** inflado hasta 180 mmHg con arranque suave y aproximación (sin sobrepaso > 3 mmHg); desinflado a 3 mmHg/s
  (tasa media 2,7-3,3 y sin oscilación visible); si oscila, ajustar `NIBP_DEFLATE_DUTY0_TABLE` o bajar `NIBP_DEFLATE_KI`.
  El registro del dashboard muestra la tasa de desinflado de cada ciclo (columna "Desinflado").
- **SD al iniciar** (DIAGNOSTICO_SD.md): con la microSD de 2 GB, 10 inicios seguidos sin alarma 0x17; si aparece, anotar la
  etapa y el rc del log.
- **Histórico** (SINCRONIZACION_HISTORICO.md): con el dashboard abierto y el AP activo, medir el caudal del histórico (panel de
  Monitoreo), comprobar que el ECG en vivo no muestra huecos mientras se copia y que tras 1 h sin enlace el atraso se recupera.
  Abrir el dashboard recién tras ~2 h de monitoreo: la presión completa (todos los ciclos) debe aparecer en ~1 min, antes que el ECG.
  Exportar el .BIN desde el navegador y compararlo con el de la tarjeta (`cmp`): deben ser idénticos en las tramas copiadas.

| Ítem | Criterio | Medido | Resultado |
|---|---|---|---|
| VT-06 offset | `NIBP_DC_ZERO_MV` ajustado | | |
| VT-07 tasa de desinflado | 3 ± 0,5 mmHg/s | | |
| VT-07 sobrepaso del inflado | ≤ 3 mmHg | | |
| SD al iniciar | 10/10 sin 0x17 | | |
| Caudal del histórico | ≥ 3 KB/s con el AP activo | | |
| Presión completa con 2 h de atraso | ≤ 2 min | | |
| .BIN exportado | idéntico a la tarjeta | | |
