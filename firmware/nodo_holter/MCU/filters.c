#include "filters.h"
#include <errno.h>
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846f
#endif

/* pi en DOBLE precisión para DISEÑAR los coeficientes del ECG. El diseño se hace en double (sin/cos de doble
 * precisión, fdlibm en newlib = mismo algoritmo que Math.sin/Math.cos de los navegadores) y recién al final se
 * redondea a float: así los coeficientes son los mismos bit a bit en el MCU, en el PC y en el navegador, que
 * replica el detector de onda R desde la SD (Nodo/data/holter_db.js, McuEcgReplica). El filtrado en sí sigue
 * en float (y CMakeLists.txt compila con -ffp-contract=off: sin FMA, cada operación redondea como en JS). */
#define PI_D 3.14159265358979323846

/* ------------------------------------------------------------------------
 *  Pasabajos RC digital de 1er orden. alpha se deriva de la frecuencia de
 *  corte deseada con la aproximación estándar de un RC discretizado:
 *
 *      alpha = dt / (RC + dt),   RC = 1 / (2*pi*fc)
 *
 *  Válida para fc << sample_rate_hz/2 (Nyquist), que se cumple en su único
 *  uso (NIBP: fc<=5 Hz @ 50 Hz).
 * ------------------------------------------------------------------------ */
static void iir_lowpass_init(iir_lowpass_t *f, float cutoff_hz, float sample_rate_hz)
{
	float dt = 1.0f / sample_rate_hz;
	float rc = 1.0f / (2.0f * (float)M_PI * cutoff_hz);

	f->alpha = dt / (rc + dt);
	f->y_prev = 0.0f;
	f->initialized = false;
}

static float iir_lowpass_apply(iir_lowpass_t *f, float x)
{
	if (!f->initialized) {
		/* Evita el transitorio de arranque desde 0: la primera muestra
		 * inicializa el estado directamente en vez de hacer que el
		 * filtro "suba" desde cero durante varias constantes de tiempo. */
		f->y_prev = x;
		f->initialized = true;
		return x;
	}

	float y = f->alpha * x + (1.0f - f->alpha) * f->y_prev;

	f->y_prev = y;
	return y;
}

/* ------------------------------------------------------------------------
 *  Pasaaltos RC digital de 1er orden:
 *      y[n] = alpha_hp * (y[n-1] + x[n] - x[n-1])
 *  con alpha_hp = RC / (RC + dt), RC = 1 / (2*pi*fc_low).
 *
 *  El pasabanda completo = pasaaltos(fc_low) seguido de pasabajos(fc_high),
 *  ambos de 1er orden: mantiene la simplicidad computacional que exige el
 *  hilo de Análisis / NIBP en tiempo real.
 * ------------------------------------------------------------------------ */
void iir_bandpass_init(iir_bandpass_t *f, float low_hz, float high_hz, float sample_rate_hz)
{
	float dt = 1.0f / sample_rate_hz;
	float rc_hp = 1.0f / (2.0f * (float)M_PI * low_hz);

	f->hp_alpha = rc_hp / (rc_hp + dt);
	f->hp_x_prev = 0.0f;
	f->hp_y_prev = 0.0f;

	iir_lowpass_init(&f->lp, high_hz, sample_rate_hz);
	f->initialized = false;
}

float iir_bandpass_apply(iir_bandpass_t *f, float x)
{
	if (!f->initialized) {
		f->hp_x_prev = x;
		f->hp_y_prev = 0.0f;
		f->initialized = true;
	}

	float hp_y = f->hp_alpha * (f->hp_y_prev + x - f->hp_x_prev);

	f->hp_x_prev = x;
	f->hp_y_prev = hp_y;

	return iir_lowpass_apply(&f->lp, hp_y);
}

/* ------------------------------------------------------------------------
 *  Biquad (RBJ Audio EQ Cookbook), a0 normalizado.
 *
 *    w0 = 2*pi*f0/fs,  alpha = sin(w0)/(2*Q)
 *    notch    : b = [1, -2cos(w0), 1]              a = [1+alpha, -2cos(w0), 1-alpha]
 *    pasaaltos: b = [(1+c)/2, -(1+c), (1+c)/2]     a = [1+alpha, -2cos(w0), 1-alpha]
 * ------------------------------------------------------------------------ */
static int biquad_params(float f0_hz, float q, float fs, double *cosw, double *alpha)
{
	if (!(fs > 0.0f) || !(q > 0.0f) || !(f0_hz > 0.0f) || !(f0_hz < 0.5f * fs)) {
		return -EINVAL;
	}

	const double w0 = 2.0 * PI_D * (double)f0_hz / (double)fs;

	*cosw = cos(w0);
	*alpha = sin(w0) / (2.0 * (double)q);
	return 0;
}

static void biquad_set(biquad_t *f, double b0, double b1, double b2, double a0, double a1, double a2)
{
	f->b0 = (float)(b0 / a0);
	f->b1 = (float)(b1 / a0);
	f->b2 = (float)(b2 / a0);
	f->a1 = (float)(a1 / a0);
	f->a2 = (float)(a2 / a0);
	f->z1 = 0.0f;
	f->z2 = 0.0f;
}

int biquad_notch_init(biquad_t *f, float f0_hz, float q, float sample_rate_hz)
{
	double c, al;

	if (biquad_params(f0_hz, q, sample_rate_hz, &c, &al) != 0) {
		return -EINVAL;
	}
	biquad_set(f, 1.0, -2.0 * c, 1.0, 1.0 + al, -2.0 * c, 1.0 - al);
	return 0;
}

int biquad_highpass_init(biquad_t *f, float fc_hz, float q, float sample_rate_hz)
{
	double c, al;

	if (biquad_params(fc_hz, q, sample_rate_hz, &c, &al) != 0) {
		return -EINVAL;
	}
	biquad_set(f, 0.5 * (1.0 + c), -(1.0 + c), 0.5 * (1.0 + c), 1.0 + al, -2.0 * c, 1.0 - al);
	return 0;
}

float biquad_prime(biquad_t *f, float x0)
{
	/* Régimen permanente con entrada constante: y = H(1)*x0, H(1) = sum(b)/(1+a1+a2). */
	float y = x0 * (f->b0 + f->b1 + f->b2) / (1.0f + f->a1 + f->a2);

	f->z2 = f->b2 * x0 - f->a2 * y;
	f->z1 = f->b1 * x0 - f->a1 * y + f->z2;
	return y;
}

float biquad_apply(biquad_t *f, float x)
{
	float y = f->b0 * x + f->z1;

	f->z1 = f->b1 * x - f->a1 * y + f->z2;
	f->z2 = f->b2 * x - f->a2 * y;
	return y;
}

/* ------------------------------------------------------------------------
 *  FIR pasabajos por ventana de Hamming:
 *      h[k] = sinc_ideal(k - M) * w[k],   M = (N-1)/2
 *      sinc_ideal(m) = sin(2*pi*fc/fs*m) / (pi*m)    (m != 0);   2*fc/fs  (m = 0)
 *      w[k] = 0.54 - 0.46*cos(2*pi*k/(N-1))
 *  y se normaliza a suma 1 (ganancia DC exactamente 1). Con N par (p. ej. 50) M es
 *  semientero: fase lineal, retardo de grupo 24.5 muestras (98 ms a 250 Hz).
 *  Hamming: atenuación en banda de rechazo >= ~53 dB nominal (con N=50 y corte de 25 Hz se mide ~63 dB
 *  desde 40 Hz: tests/test_ecg_analysis.c), transición ~3.3*fs/N (16 Hz con N=50).
 * ------------------------------------------------------------------------ */
int fir_lowpass_init(fir_lowpass_t *f, uint16_t taps, float cutoff_hz, float sample_rate_hz)
{
	if (taps < 3 || taps > FIR_LP_MAX_TAPS || !(sample_rate_hz > 0.0f) ||
	    !(cutoff_hz > 0.0f) || !(cutoff_hz < 0.5f * sample_rate_hz)) {
		return -EINVAL;
	}

	/* Diseño en double (ver PI_D) y redondeo a float de cada coeficiente; la normalización, en float. */
	const double m = 0.5 * (double)(taps - 1U);
	const double wc = 2.0 * PI_D * (double)cutoff_hz / (double)sample_rate_hz;
	float sum = 0.0f;

	memset(f, 0, sizeof(*f));
	f->n = taps;

	for (uint16_t k = 0; k < taps; k++) {
		const double d = (double)k - m;
		const double ideal = (fabs(d) < 1e-6) ? wc / PI_D : sin(wc * d) / (PI_D * d);
		const double w = 0.54 - 0.46 * cos(2.0 * PI_D * (double)k / (double)(taps - 1U));

		f->h[k] = (float)(ideal * w);
		sum += f->h[k];
	}
	for (uint16_t k = 0; k < taps; k++) {
		f->h[k] /= sum;
	}
	return 0;
}

void fir_lowpass_prime(fir_lowpass_t *f, float x0)
{
	for (uint16_t k = 0; k < f->n; k++) {
		f->x[k] = x0;
	}
	f->idx = 0;
}

float fir_lowpass_apply(fir_lowpass_t *f, float x)
{
	const uint16_t n = f->n;
	const uint16_t idx = f->idx;
	const float *h = f->h;
	float acc = 0.0f;
	uint16_t k = 0;

	f->x[idx] = x;

	/* h[0] multiplica la muestra más nueva (x[idx]); luego hacia atrás con envoltura. */
	for (int i = idx; i >= 0; i--) {
		acc += h[k++] * f->x[i];
	}
	for (int i = (int)n - 1; i > (int)idx; i--) {
		acc += h[k++] * f->x[i];
	}

	f->idx = (uint16_t)((idx + 1U == n) ? 0U : idx + 1U);
	return acc;
}
