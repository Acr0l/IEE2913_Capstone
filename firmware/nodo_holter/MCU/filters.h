#ifndef FILTERS_H_
#define FILTERS_H_

#include <stdint.h>
#include <stdbool.h>

/* ============================================================================
 *  filters.h — Filtros digitales para procesamiento ONLINE.
 *
 *  Contenido:
 *    - IIR de 1er orden (pasabajos / pasabanda): usados por la ruta AC del NIBP
 *      (0.5-5 Hz) para extraer la envolvente oscilométrica.
 *    - Biquad IIR de 2º orden (notch y pasaaltos Butterworth): cadena de ECG.
 *    - FIR pasabajos de fase lineal (seno cardinal x ventana de Hamming): cadena de ECG.
 *
 *  Cadena de ECG (ecg_analysis.c):   crudo -> notch 50/100 Hz -> pasaaltos 2º orden 7 Hz
 *                                          -> FIR pasabajos de ECG_FIR_LP_TAPS muestras.
 *  Las 50 muestras del FIR se usan EXCLUSIVAMENTE para el pasabajos; el corte de baja
 *  frecuencia (línea de base) y la eliminación de red van en etapas recursivas aparte.
 *
 *  Todo es aritmética float de una sola precisión (Cortex-M4F con FPU): el FIR de 50
 *  coeficientes cuesta ~50 MAC por muestra (12 500 MAC/s a 250 Hz), despreciable.
 * ============================================================================ */

/* ---- IIR pasabajos de 1er orden: y[n] = alpha*x[n] + (1-alpha)*y[n-1] --- */
typedef struct {
	float alpha;
	float y_prev;
	bool  initialized;
} iir_lowpass_t;

/* (El pasabajos se usa solo dentro del pasabanda: sus funciones son internas de filters.c.) */

/* ---- IIR pasabanda = pasaaltos de 1er orden (corte inferior) seguido de
 * pasabajos de 1er orden (corte superior), ambos de 1er orden (mantiene la
 * simplicidad computacional). La salida queda centrada en 0 (sin DC): el
 * primer valor tras init es 0. Solo NIBP: 0.5-5 Hz (el ECG usa biquad + FIR, ver arriba). ---- */
typedef struct {
	/* Etapa pasaaltos (remueve la componente DC / deriva de línea base) */
	float hp_alpha;
	float hp_x_prev;
	float hp_y_prev;
	/* Etapa pasabajos (remueve ruido de alta frecuencia) */
	iir_lowpass_t lp;
	bool initialized;
} iir_bandpass_t;

void  iir_bandpass_init(iir_bandpass_t *f, float low_hz, float high_hz, float sample_rate_hz);
float iir_bandpass_apply(iir_bandpass_t *f, float x);

/* ---- Biquad IIR de 2º orden, forma directa II transpuesta:
 *      y = b0*x + z1;  z1 = b1*x - a1*y + z2;  z2 = b2*x - a2*y
 * (a0 normalizado a 1). Coeficientes por las fórmulas del "Audio EQ Cookbook" (RBJ). ---- */
typedef struct {
	float b0, b1, b2;
	float a1, a2;
	float z1, z2;
} biquad_t;

/* Notch (rechaza-banda) en f0_hz con factor de calidad q (ancho de banda -3 dB = f0/q).
 * Ganancia 1 en DC. Requiere 0 < f0_hz < sample_rate_hz/2. Devuelve 0 o -EINVAL. */
int   biquad_notch_init(biquad_t *f, float f0_hz, float q, float sample_rate_hz);

/* Pasaaltos de 2º orden en fc_hz; q = 0.70710678 da Butterworth (maximamente plano).
 * Ganancia 0 en DC. Devuelve 0 o -EINVAL. */
int   biquad_highpass_init(biquad_t *f, float fc_hz, float q, float sample_rate_hz);

/* Deja el estado interno en régimen permanente para una entrada constante x0 (sin
 * transitorio de arranque). Devuelve la salida correspondiente (ganancia DC * x0). */
float biquad_prime(biquad_t *f, float x0);

float biquad_apply(biquad_t *f, float x);

/* ---- FIR pasabajos de fase lineal --------------------------------------------------- */
#define FIR_LP_MAX_TAPS 64

typedef struct {
	float    h[FIR_LP_MAX_TAPS];   /* coeficientes (simétricos, suma = 1 -> ganancia DC 1) */
	float    x[FIR_LP_MAX_TAPS];   /* historial circular de entradas */
	uint16_t n;                    /* nº de coeficientes (= orden + 1) */
	uint16_t idx;                  /* posición donde se escribe la próxima muestra */
} fir_lowpass_t;

/* Diseña por ventana de Hamming un pasabajos de `taps` coeficientes con corte (-6 dB) en
 * cutoff_hz. Retardo de grupo = (taps-1)/2 muestras. Devuelve 0 o -EINVAL. */
int   fir_lowpass_init(fir_lowpass_t *f, uint16_t taps, float cutoff_hz, float sample_rate_hz);

/* Llena el historial con x0 (sin transitorio de arranque). */
void  fir_lowpass_prime(fir_lowpass_t *f, float x0);

float fir_lowpass_apply(fir_lowpass_t *f, float x);

#endif /* FILTERS_H_ */
