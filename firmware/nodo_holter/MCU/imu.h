#ifndef IMU_H_
#define IMU_H_

#include <stdint.h>
#include "app_config.h" /* IMU_AXES */

/* ============================================================================
 *  imu.h — IMU de 6 ejes (su señal sirve para la correlación cruzada con el
 *  ECG en el filtro LMS OFFLINE).
 *
 *  ESTADO: NO SE USA (decisión del equipo). Sin hardware ni modelo definido.
 *  imu_init()/imu_read() NO se llaman desde ningún lado (en main.c imu_init() está comentada);
 *  el nodo de devicetree "imu0" está "disabled". La SD reserva el tipo de trama 6 para el IMU
 *  (sd_format.h), pero no se escribe nada de él.
 *
 *  TODO-CONFIRM: el modelo de IMU y su dirección I2C real no están definidos (ver
 *  holter_common.dtsi, nodo "imu0"). Este módulo es un STUB seguro: si el dispositivo
 *  no está listo, imu_read() devuelve ceros y loguea una única advertencia, sin bloquear ni
 *  afectar al resto del sistema (ECG, NIBP y BLE no dependen del IMU).
 *
 *  Al definir el componente real: 1) habilitar el nodo en holter_common.dtsi con el compatible/reg
 *  correctos, 2) reemplazar el cuerpo de imu_read() por las llamadas al driver de Zephyr
 *  correspondiente (o bit-banging I2C directo si no hay driver estándar), sin cambiar la firma
 *  de la función, y 3) leerlo desde ecg_analysis.c y escribirlo en la SD (ver imu.c).
 * ============================================================================ */

void imu_init(void);

/* Lee los 6 ejes (3 acel + 3 giro); sus datos crudos irían a la microSD junto
 * con el ECG. Muestreo simultáneo con el ECG (misma tasa, 250 Hz), llamado
 * desde ecg_analysis.c. */
void imu_read(int16_t axes[IMU_AXES]);

#endif /* IMU_H_ */
