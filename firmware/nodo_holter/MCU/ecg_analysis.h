#ifndef ECG_ANALYSIS_H_
#define ECG_ANALYSIS_H_

/* ============================================================================
 *  ecg_analysis.h — Adquisición y análisis de ECG en tiempo real.
 *
 *  Cubre las tareas "Adquisición Autónoma (Nivel Hardware)" y
 *  "Análisis (Prioridad Alta)":
 *
 *    - El muestreo a 250 Hz lo hace el HARDWARE (saadc_stream.c):
 *        TIMER3 --COMPARE0--> PPI --> SAADC.SAMPLE, sobremuestreo x16 en modo
 *        Burst, resultado a RAM por EasyDMA. La CPU no interviene hasta que un
 *        buffer completo está listo (ISR del SAADC, nivel NVIC 3).
 *    - Este módulo es el hilo CONSUMIDOR de esos buffers (PRIO_ANALYSIS_THREAD):
 *        * publica la muestra de presión de 50 Hz para el Hilo NIBP cuando el
 *          buffer trae los canales DC/AC;
 *        * filtra cada muestra de ECG por dos ramas (filters.h, app_config.h sección 7): DETECCIÓN
 *          (notch 50/100 Hz -> pasaaltos 7 Hz -> FIR 25 Hz) para la onda R, la FC y la calidad, y
 *          TELEMETRÍA (pasaaltos 0.5 Hz -> FIR 40 Hz) para el dashboard;
 *        * corre el detector de onda R por derivada (umbral adaptativo al pico del QRS) y calcula
 *          HR = 60*fs / mediana de los últimos R-R; taqui/bradicardia exigen varios latidos seguidos;
 *        * acumula ECG_SAMPLES_PER_PACKET muestras en g_telemetry.ecg_fifo y
 *          señaliza g_ecg_packet_ready_sem (Fast_Telemetry, 5 Hz);
 *        * encola bloques de 50 muestras CRUDAS hacia la SD (storage_put_ecg; sin efecto si la SD
 *          está desactivada);
 *        * evalúa umbrales de taquicardia/bradicardia, saturación del ADC
 *          sostenida > 500 ms (ECG-5) y ruido sostenido 10 s (cociente spk/nrm del detector con acumulador
 *          con fuga, ver ECG_Q_* en app_config.h);
 *
 *  Gestión de energía / determinismo (llamado exclusivamente desde
 *  state_machine.c en cada transición de estado): TIMER3, PPI y SAADC SOLO
 *  están activos mientras el sistema está en un estado de adquisición
 *  (Adquisición ECG, NIBP, Descarga de manguito, Falla). Fuera de esos estados
 *  (Reposo, Apagado Seguro) todo el muestreo está apagado y el hilo de
 *  Análisis queda bloqueado esperando buffers sin consumir CPU. watchdog.c
 *  solo EXIGE el checkpoint de Análisis mientras el sistema adquiere.
 * ============================================================================ */

void ecg_analysis_init(void);

/* Arranca (o reanuda) el muestreo de ECG a 250 Hz: reinicia la cadena de filtros,
 * el detector de onda R y los contadores de saturación/ruido para no
 * arrastrar estado de una sesión anterior, y luego lanza TIMER3 + PPI + SAADC
 * (saadc_stream_start).
 * Idempotente (no-op si ya estaba corriendo). Solo debe llamarse desde
 * state_machine_set() al entrar a un estado de adquisición activa. */
void ecg_analysis_start(void);

/* Detiene TIMER3, PPI y SAADC (ahorro de energía / determinismo: ver
 * comentario arriba). Idempotente. Solo debe llamarse desde
 * state_machine_set() al salir de todos los estados de adquisición
 * activa. */
void ecg_analysis_stop(void);

#endif /* ECG_ANALYSIS_H_ */
