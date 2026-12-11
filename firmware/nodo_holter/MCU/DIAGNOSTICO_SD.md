# Alarma de SD (0x17) al iniciar el monitoreo: diagnóstico

## Cuándo levanta 0x17 el firmware
1. **No se pudo abrir el archivo de la sesión:** falla el init de la tarjeta, el montaje FAT, el nombre, la apertura o el encabezado.
2. **Poco espacio libre al abrir:** menos de `SD_MIN_FREE_MB` (60 MB). La alarma sube pero se graba igual.
3. **Error de escritura** que persiste tras 2 reaperturas, o tarjeta llena.

En una tarjeta de 2 GB con espacio, el caso 2 no aplica. El caso 3 no ocurre "al iniciar". Queda el caso 1.

## Qué estaba mal en el método de detección (corregido)
**Un solo fallo en el primer intento bastaba para declarar falla.** La apertura se hacía una vez, ~300 ms después de dar VCC, y si fallaba:

- el estado pasaba a ERROR y se levantaba 0x17;
- el reintento recién llegaba a los 30 s.

Si ese reintento funcionaba, la alarma se retiraba, pero el Nodo ya la había notificado y quedaba en el banner hasta el ACK.

Una microSD de 2 GB es casi siempre **SDSC** (capacidad estándar, direccionamiento por bytes). Zephyr la soporta, pero estas tarjetas suelen tardar más que las SDHC en aceptar la inicialización (ACMD41) justo después del encendido. Es el escenario típico en que el primer intento falla y el segundo funciona.

Ahora:

- **Hasta 4 intentos completos**, separados 750 ms (`SD_OPEN_ATTEMPTS`, `SD_OPEN_RETRY_MS`). Cada intento hace deinit del disco, suspende y reanuda el SPI, y repite init + mount.
  - Mientras tanto el estado sigue en OPENING: el bit de error de Slow_Telemetry no se publica y no hay alarma.
  - El ECG que llega espera en la cola de la SD (4,8 s) y se graba al abrir: el comienzo de la sesión no se pierde.
  - Si un intento funciona, no queda rastro salvo una línea de log (`SD: abierta al intento N de 4`).
- **Diagnóstico del fallo.** Si los 4 fallan, el log y el evento `SDF_SD_ERROR` de la SD (que se escribe en cuanto la tarjeta vuelve) dicen **la etapa** (1 init, 2 montaje FAT, 3 nombre, 4 apertura, 5 encabezado), el código de retorno y los intentos.
  - `read_holter.py` lo muestra como `SD: error de SD (etapa init de la tarjeta, rc -5, intentos 4)`.
- **SPI a 4 MHz** (antes 8 MHz). La tarjeta se inicializa a 400 kHz y después sube a `spi-max-frequency`. Con cableado de prototipo, 8 MHz puede fallar recién en el montaje (etapa 2) aunque el init pase. 4 MHz sobra para el caudal: ~400 KB/s contra ~0,5 KB/s de grabación más el histórico.

Prueba en PC (`tests/test_storage_sd.c`):

- con la tarjeta fallando los 2 primeros init no hay alarma y se graba al 3.º;
- con todos fallando hay **una** alarma y queda el diagnóstico;
- al volver la tarjeta se abre un archivo nuevo de la misma sesión.

## Si la alarma sigue apareciendo: qué mirar en el hardware
Por orden de probabilidad, según la etapa que informe el log:

| Etapa | Causa probable | Qué hacer |
|---|---|---|
| 1, init de la tarjeta | La tarjeta no responde a la inicialización SPI | **Caída de VCC al energizar la tarjeta.** VCC (P0.13) alimenta OLED, DS3231, ADS1115 y microSD a la vez, y una SD consume picos de 50–100 mA al inicializar. Medir VCC con osciloscopio en el inicio. Agregar ≥ 10 µF + 100 nF junto al zócalo. Confirmar que el switch de VCC de la SuperMini entrega esa corriente. |
| 1 | MISO sin pull-up / CS flotando con VCC encendido | Pull-up de 10–47 kΩ en MISO (DAT0) y en CS hacia el VCC de la tarjeta. El firmware deja el CS desconectado en Reposo y recién lo maneja tras el settle de VCC (300 ms). |
| 1 | Módulo de SD con regulador de 3,3 V alimentado desde 3,3 V | Los módulos "para Arduino" con AMS1117 y buffers de nivel no funcionan bien con 3,3 V de entrada. Usar un zócalo directo (sin regulador ni conversor de nivel) o alimentar el módulo con 5 V. |
| 2, montaje FAT | Formato o integridad de señal | Formatear con *SD Card Formatter* (SD Association) en **FAT16/FAT** para 2 GB (FAT32 también sirve). Revisar la longitud de los cables de SCK/MOSI/MISO. |
| 4–5, apertura / encabezado | Tarjeta protegida o dañada | Probar otra tarjeta. Si es SDHC de 4–32 GB en FAT32 y funciona, el problema es la tarjeta SDSC. |
| Ninguna, pero 0x17 sube | Espacio libre < 60 MB | El log dice `SD: poco espacio libre (N MB)`. Borrar sesiones viejas. |

## Cómo verlo
- **Log USB/RTT al iniciar:** `disk_access_init rc=…`, `fs_mount rc=…`, `SD: apertura fallida (intento N de 4, etapa E, rc=R)`, y luego `microSD montada…` o el error final con la etapa.
- **En la tarjeta:** `python python/read_holter.py ARCHIVO.BIN --events` muestra el evento `SD` con la etapa.

## Borrar la tarjeta desde el dashboard
**Modo técnico → Borrar registros de la microSD** (dos clics, con el PIN). Sirve para dejar la tarjeta libre antes de monitorear sin sacarla del Holter.

- Solo en **Reposo**: con un monitoreo en curso el Nodo lo rechaza (409) y el Holter también (`Session_Control` `02` → error ATT 0x13).
- El Holter enciende VCC, inicializa y monta la tarjeta, borra los archivos **`.BIN` de la raíz** (los suyos), desmonta y vuelve a apagar VCC. Otros archivos o carpetas que alguien haya copiado se respetan.
- Avance y resultado en Slow_Telemetry[31-33] (`SD_ERASE_*` y archivos borrados); el dashboard muestra "Borrando la tarjeta…" y luego "Tarjeta libre: N registros borrados", o el fallo. Si falla, la tarjeta no respondió o no montó (mismas causas de la tabla de arriba).
- Lo ya copiado al navegador no se borra (eso es **Borrar de este equipo**, en el Registro).
- Prueba en PC (`tests/test_storage_sd.c`): borra 5 `.BIN` (incluida una extensión en minúsculas), deja un `.TXT` y una carpeta, se rechaza con sesión abierta y falla limpio si la tarjeta no inicializa.
