# Auditoría del firmware MCU (17-10-2026)

Método: lectura del código contra los 16 pasos del plan, compilación y ejecución de las pruebas en PC, y
verificación de los símbolos de nrfx contra las cabeceras reales (nrfx 4.0.1 + CMSIS 5). **No se compiló con
Zephyr/NCS ni se probó en el equipo.**

## Corregido en esta auditoría
1. **Fusión incompleta (MCU.zip).** Faltaban `nibp_algo`, `nibp_health`, `nibp_sched`, el corte por hardware y el
   temporizador de 180 s (`nibp_hw`, pasos 5–6) e `idx0` del SAADC (paso 8). Ya incorporados.
2. **GPIOTE encendía el riel en el arranque (grave).** El canal GPIOTE en modo tarea con valor inicial alto
   fuerza P0.09 en alto al configurarse y deja sin efecto al registro OUT del GPIO. Ahora el canal se configura
   solo en `nibp_hw_overpressure_arm()` (con el riel ya encendido), se libera en `_disarm()` dejando el pin en
   bajo, y `nibp_hw_rail_off()`/`nibp_hw_cut()` también disparan la tarea CLR por software.
3. **Símbolos de HAL inexistentes en nrfx 4.x** (`NRF_COMP_REF_Int2V4`, `NRF_COMP_SHORT_*_STOP_MASK`,
   `NRF_COMP_ISOURCE_OFF`: el nRF52840 no tiene ISOURCE). El COMP se maneja ahora por registros con macros del MDK;
   las llamadas restantes (GPIOTE, GPPI) se verificaron contra las cabeceras reales.
4. **Orden de parada.** `session.c` detenía el ECG antes de cortar bomba y válvula; el plan (§7) pide el aborto
   NIBP primero. Ahora se aborta antes y después del cambio de estado, también en el Apagado Seguro.

## Verificado y correcto
Divisor 3,0 + calibración de 2 puntos, umbral 6,0 V, LUT de 10 puntos, histéresis 0x11, `request_now`,
`nibp_hw_safe_init()` primero en `main()`, PWM 100 Hz, rampa 30→80 % en 8×50 ms, objetivo adaptativo 120–250 (180 la
primera), tiempos < 180 s con `BUILD_ASSERT`, planificador de 40 slots, SD v2 (hilo único, 60 MB, reintento 30 s),
Kconfig `default y`, `FS_FATFS_LFN=n`, telemetría bits 6/7 y NaN, y coherencia con el Nodo (UUID, tramas, alarmas,
rangos de umbral). Pruebas en PC: algoritmo, planificador, detector, hilo SD con `read_holter.py` y
`verify_session.py`: todas pasan.

## Pendiente (no se puede cerrar sin el equipo)
- Compilar con `west` en el NCS fijado (el primer build puede mostrar errores que esta revisión no ve).
- Placeholders marcados TODO-CONFIRM: `NIBP_COMP_THUP/THDOWN` (63/60), `NIBP_HW_CUT_MMHG` (285), recta de presión
  (`NIBP_DC_OFFSET_CODE`=0, `NIBP_DC_MMHG_PER_CODE` genérica), `NIBP_ZERO_CHECK_ENABLED`=0 (el chequeo de cero
  está apagado hasta fijar la recta), calibración de batería (identidad), LUT de batería (curva típica), duty de
  arranque de la bomba y umbrales del detector (caracterización con ≥ 50 ciclos sanos).
- `NIBP_COMP_GPIOTE_CH` = 7 es fijo: confirmar que el driver GPIO de Zephyr no use ese canal (con pocos pines
  con interrupción no debería).
- Con el PWM corriendo, `nibp_hw_cut()` no puede forzar los pines de bomba/válvula (los maneja el periférico):
  el corte efectivo es el del riel.
- Nodo (ESP32): no se compiló; se revisó el protocolo y el JS (`node --check`).

---

# Revisión del 20-10-2026 (veredicto IEE2913)

Método: lectura del código, pruebas en PC con el **código real** (`ecg_analysis.c` compilado con el Zephyr
simulado, ver `tests/test_ecg_analysis.c`) y revisión de diffs para lo que no compila en PC. **Sigue sin compilarse
con west/NCS ni probarse en el equipo.**

## Corregido
1. **Alarma 0x12 por ruido inalcanzable (A).** Reproducido con el código real: con ruido blanco, senoidales de escala
   completa o red fuerte la alarma nunca subía. Reemplazada por una métrica de ventana (`spk/nrm` del detector con
   acumulador con fuga y retención tras saturación/salto). Constantes `ECG_Q_*` en `app_config.h`. Pruebas: ruido,
   interferencias y recortes disparan; ECG limpio, bradicardia 40, taquicardia 180, R pequeña, deriva respiratoria,
   salto aislado, ráfaga de 1,5 s y red de 2500 códigos **no**; tras 12 s de ruido la alarma sube una vez y se retira.
2. **Señal del dashboard (B).** Segunda rama de telemetría 0,5-40 Hz; la de 7-25 Hz queda para detección.
3. **Contador en Fast_Telemetry (C).** 102 B (contador u16 al final). `packet_break()` lo adelanta si se descarta un buffer.
4. **Warnings (1.2, 1.3).** `PARTITION_ID` (con respaldo `#ifndef`) y `interval_us / 1250`.
5. **Canal GPIOTE 7.** `nibp_hw_overpressure_arm()` comprueba que esté libre; si no, `-EBUSY` y el ciclo sigue con el corte SW.
6. **Comentarios:** `prj.conf` (no se reanuda tras WDT), `filters.c` (~63 dB medidos), encabezados de BLE y diag.
7. **Presión (G).** Razones y suavizado ajustables con `-D` (`#ifndef`); valores sin cambiar.

## Sin cambiar a propósito
- **F (SMP/bonding):** requiere hardware para validar (un pairing fallido puede dejar al Nodo sin enlace).
- **H (pulsador EMB-6):** depende de si quitarlo fue decisión de diseño.
- **Notch 50/100 Hz** (redundante pero inocuo), **cola de la SD** (4,8 s de margen) y calibración `TODO-CONFIRM`.

## Pendiente (no se puede cerrar sin el equipo)
Lo de la sección anterior, más: compilar, ajustar `ECG_Q_SNR_MIN` con señal real y confirmar `NIBP_COMP_GPIOTE_CH` (log de arranque).
