/*
 * vosk_fir.h - 48 kHz -> 16 kHz decimating low-pass filter for mod_vosk (plain C, no FreeSWITCH dependency, so the
 * standalone test tools/asr-fir-test/fir_test.c compiles exactly this code).
 *
 * Design (2026-12-09, replaces the 13-tap FIR that let energy above 8 kHz alias into the speech band):
 *   - linear-phase FIR, windowed sinc, VOSK_FIR_TAPS = 127 taps (group delay 63 input samples = 1.3 ms)
 *   - Kaiser window, beta = VOSK_FIR_KAISER_BETA (6.0: about 63 dB stopband)
 *   - cutoff (-6 dB point) VOSK_FIR_CUTOFF_HZ = 7750 Hz at fs = 48000 Hz; passband flat to 7 kHz, stopband from 8.5 kHz
 *   - DC gain normalised to exactly 1
 *   - polyphase decimation by 3: only the kept output samples are computed (127 MAC per output, ~2 M MAC/s per call)
 *   - the last 126 input samples and the decimation phase are carried across frames, so any split of the input into
 *     frames gives bit-identical output (no frame-boundary clicks)
 * Coefficients are computed once at module load by vosk_fir_design() (double precision, stored as float).
 */
#ifndef VOSK_FIR_H
#define VOSK_FIR_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#define VOSK_FIR_TAPS 127
#define VOSK_FIR_HIST (VOSK_FIR_TAPS - 1)
#define VOSK_FIR_DECIM 3
#define VOSK_FIR_FS_HZ 48000.0
#define VOSK_FIR_CUTOFF_HZ 7750.0
#define VOSK_FIR_KAISER_BETA 6.0

static float vosk_fir_coef[VOSK_FIR_TAPS];

typedef struct {
	int16_t hist[VOSK_FIR_HIST]; /* the last VOSK_FIR_HIST input samples, oldest first */
	int phase;					 /* input samples still to skip before the next kept output (0..2) */
} vosk_fir_state_t;

/* Modified Bessel function of the first kind, order 0 (power series; converges fast for the beta used here) */
static double vosk_fir_bessel_i0(double x)
{
	double sum = 1.0, term = 1.0, q = x * x / 4.0;
	int k;

	for (k = 1; k < 50; k++) {
		term *= q / ((double)k * (double)k);
		sum += term;
		if (term < sum * 1e-12) break;
	}
	return sum;
}

static void vosk_fir_design(void)
{
	const double pi = 3.14159265358979323846;
	const double fc = VOSK_FIR_CUTOFF_HZ / VOSK_FIR_FS_HZ; /* normalised cutoff, cycles per sample */
	const double m = (VOSK_FIR_TAPS - 1) / 2.0;
	const double i0b = vosk_fir_bessel_i0(VOSK_FIR_KAISER_BETA);
	double h[VOSK_FIR_TAPS], sum = 0.0;
	int n;

	for (n = 0; n < VOSK_FIR_TAPS; n++) {
		double t = n - m;
		double sinc = (t == 0.0) ? 2.0 * fc : sin(2.0 * pi * fc * t) / (pi * t);
		double r = t / m;
		double w = vosk_fir_bessel_i0(VOSK_FIR_KAISER_BETA * sqrt(1.0 - r * r)) / i0b;
		h[n] = sinc * w;
		sum += h[n];
	}
	for (n = 0; n < VOSK_FIR_TAPS; n++) vosk_fir_coef[n] = (float)(h[n] / sum);
}

static void vosk_fir_reset(vosk_fir_state_t *st)
{
	memset(st->hist, 0, sizeof(st->hist));
	st->phase = 0;
}

/* Filters n input samples (48 kHz) and writes the kept outputs (16 kHz) to out. Returns the number written; out must
 * hold at least n / 3 + 1 samples (the function never writes more than out_cap). in and out must not overlap. */
static int vosk_fir_process(vosk_fir_state_t *st, const int16_t *in, int n, int16_t *out, int out_cap)
{
	int total = VOSK_FIR_HIST + n; /* virtual buffer: hist[0..HIST-1] followed by in[0..n-1] */
	int p = VOSK_FIR_HIST + st->phase; /* virtual index of the newest sample of the next kept output */
	int count = 0;
	int k;

	for (; p < total && count < out_cap; p += VOSK_FIR_DECIM) {
		int start = p - VOSK_FIR_HIST; /* virtual index of the oldest sample in the window */
		float acc = 0.0f;

		/* coefficient k multiplies sample (p - k); the filter is symmetric, so the order of the sum is fixed and the
		 * same whatever the framing, which keeps the output bit-identical */
		if (start >= VOSK_FIR_HIST) {
			const int16_t *x = in + (p - VOSK_FIR_HIST);
			for (k = 0; k < VOSK_FIR_TAPS; k++) acc += vosk_fir_coef[k] * (float)x[-k];
		} else {
			for (k = 0; k < VOSK_FIR_TAPS; k++) {
				int v = p - k;
				int16_t s = (v < VOSK_FIR_HIST) ? st->hist[v] : in[v - VOSK_FIR_HIST];
				acc += vosk_fir_coef[k] * (float)s;
			}
		}
		acc += (acc >= 0.0f) ? 0.5f : -0.5f;
		if (acc > 32767.0f) acc = 32767.0f;
		else if (acc < -32768.0f) acc = -32768.0f;
		out[count++] = (int16_t)acc;
	}
	st->phase = p - total; /* 0..2: samples of the next frame to skip before the next kept output */
	if (st->phase < 0) st->phase = 0; /* only when out_cap stopped the loop early (caller error) */

	/* keep the last HIST samples of the virtual buffer */
	if (n >= VOSK_FIR_HIST) {
		memcpy(st->hist, in + (n - VOSK_FIR_HIST), sizeof(st->hist));
	} else {
		memmove(st->hist, st->hist + n, (VOSK_FIR_HIST - n) * sizeof(int16_t));
		memcpy(st->hist + (VOSK_FIR_HIST - n), in, n * sizeof(int16_t));
	}
	return count;
}

#endif
