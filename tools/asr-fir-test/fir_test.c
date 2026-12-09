/*
 * Standalone acceptance test for mod_vosk's 48 kHz -> 16 kHz decimating filter (src/mod/asr_tts/mod_vosk/vosk_fir.h).
 * No FreeSWITCH needed. Build (x64 Native Tools prompt):  cl /O2 /W3 fir_test.c   then run fir_test.exe
 *
 * Checks (ASR tuning brief, task 1):
 *   1. stopband: tones 8.5-24 kHz attenuated by at least 60 dB (measured on the 16 kHz output, i.e. after aliasing)
 *   2. passband: tones 50 Hz-7 kHz within +/-1 dB
 *   3. framing: identical output (bit for bit) for one buffer, 20 ms frames, and random frame sizes 1..2000
 *   4. clicks: 1 kHz tone through 20 ms frames matches the ideal delayed sine (no discontinuity at frame edges)
 * The old 13-tap filter is measured as well, for comparison only.
 * Exit code 0 = all checks pass.
 */
#define _USE_MATH_DEFINES
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "../../src/mod/asr_tts/mod_vosk/vosk_fir.h"

#define FS 48000
#define SECONDS 2
#define N_IN (FS * SECONDS)
#define SKIP_OUT 200 /* output samples skipped for the filter transient */

static int16_t in_buf[N_IN];
static int16_t out_a[N_IN / 3 + 4], out_b[N_IN / 3 + 4];

static void make_tone(double f, double amp)
{
	for (int i = 0; i < N_IN; i++) in_buf[i] = (int16_t)lrint(amp * sin(2.0 * M_PI * f * i / FS));
}

static int run_framed(int16_t *out, int frame)
{
	vosk_fir_state_t st;
	int pos = 0, n = 0;
	vosk_fir_reset(&st);
	while (pos < N_IN) {
		int len = frame > 0 ? frame : 1 + rand() % 2000;
		if (len > N_IN - pos) len = N_IN - pos;
		n += vosk_fir_process(&st, in_buf + pos, len, out + n, N_IN / 3 + 4 - n);
		pos += len;
	}
	return n;
}

static double rms(const int16_t *x, int from, int to)
{
	double s = 0.0;
	for (int i = from; i < to; i++) s += (double)x[i] * x[i];
	return sqrt(s / (to - from));
}

/* old 13-tap filter (mod_vosk.c up to 2026-11-30), one buffer, for comparison */
static double old_gain_db(double f, double amp)
{
	static const float T[13] = {-0.0030f, -0.0090f, -0.0124f, 0.0220f, 0.1187f, 0.2375f, 0.2924f,
								0.2375f,  0.1187f,  0.0220f,  -0.0124f, -0.0090f, -0.0030f};
	int n = 0;
	make_tone(f, amp);
	for (int s = 0; s + 12 < N_IN; s += 3) {
		float acc = 0.0f;
		for (int k = 0; k < 13; k++) acc += (float)in_buf[s + k] * T[k];
		out_a[n++] = (int16_t)acc;
	}
	return 20.0 * log10((rms(out_a, SKIP_OUT, n - 10) + 1e-9) / (amp / sqrt(2.0)));
}

int main(void)
{
	const double amp = 20000.0;
	int fail = 0;
	double worst_stop = -999.0, worst_stop_f = 0, pass_max = -99, pass_min = 99, pass_min_f = 0, pass_max_f = 0;

	vosk_fir_design();
	printf("vosk_fir: %d taps, Kaiser beta %.1f, cutoff %.0f Hz, decimate by %d\n", VOSK_FIR_TAPS, VOSK_FIR_KAISER_BETA,
		   VOSK_FIR_CUTOFF_HZ, VOSK_FIR_DECIM);

	/* 1. stopband */
	for (double f = 8500.0; f < 24000.0; f += 50.0) {
		int n;
		double g;
		make_tone(f, amp);
		n = run_framed(out_a, 960);
		g = 20.0 * log10((rms(out_a, SKIP_OUT, n) + 1e-9) / (amp / sqrt(2.0)));
		if (g > worst_stop) { worst_stop = g; worst_stop_f = f; }
	}
	printf("1. stopband 8.5-24 kHz: worst %.1f dB at %.0f Hz  -> %s (need <= -60 dB)\n", worst_stop, worst_stop_f,
		   worst_stop <= -60.0 ? "PASS" : "FAIL");
	fail |= worst_stop > -60.0;

	/* 2. passband */
	for (double f = 50.0; f <= 7000.0; f += 50.0) {
		int n;
		double g;
		make_tone(f, amp);
		n = run_framed(out_a, 960);
		g = 20.0 * log10(rms(out_a, SKIP_OUT, n) / (amp / sqrt(2.0)));
		if (g > pass_max) { pass_max = g; pass_max_f = f; }
		if (g < pass_min) { pass_min = g; pass_min_f = f; }
	}
	printf("2. passband 50 Hz-7 kHz: %+.3f dB (%.0f Hz) .. %+.3f dB (%.0f Hz)  -> %s (need within +/-1 dB)\n", pass_min,
		   pass_min_f, pass_max, pass_max_f, (pass_min >= -1.0 && pass_max <= 1.0) ? "PASS" : "FAIL");
	fail |= (pass_min < -1.0 || pass_max > 1.0);

	/* 3. framing: noise + tones, one buffer vs 20 ms frames vs random frames (several seeds) */
	{
		int ok = 1, n1, n2;
		srand(12345);
		for (int i = 0; i < N_IN; i++)
			in_buf[i] = (int16_t)(8000.0 * sin(2.0 * M_PI * 440.0 * i / FS) + 6000.0 * sin(2.0 * M_PI * 11000.0 * i / FS) +
								  (rand() % 8001) - 4000);
		n1 = run_framed(out_a, N_IN);
		n2 = run_framed(out_b, 960);
		ok &= (n1 == n2) && !memcmp(out_a, out_b, n1 * sizeof(int16_t));
		for (int seed = 1; seed <= 20 && ok; seed++) {
			srand(seed);
			n2 = run_framed(out_b, 0);
			ok &= (n1 == n2) && !memcmp(out_a, out_b, n1 * sizeof(int16_t));
		}
		for (int fr = 1; fr <= 7 && ok; fr++) { /* tiny frames, including sizes not divisible by 3 */
			n2 = run_framed(out_b, fr);
			ok &= (n1 == n2) && !memcmp(out_a, out_b, n1 * sizeof(int16_t));
		}
		printf("3. framing: one buffer vs 20 ms, 20 random framings and frames of 1..7 samples: %d outputs, %s\n", n1,
			   ok ? "bit-identical -> PASS" : "DIFFERENT -> FAIL");
		fail |= !ok;
	}

	/* 4. clicks: 1 kHz through 20 ms frames vs the ideal sine delayed by the group delay (63 in = 21 out samples) */
	{
		int n;
		double maxerr = 0.0, g;
		make_tone(1000.0, amp);
		n = run_framed(out_a, 960);
		g = rms(out_a, SKIP_OUT, n) / (amp / sqrt(2.0));
		for (int m = SKIP_OUT; m < n; m++) {
			double ideal = g * amp * sin(2.0 * M_PI * 1000.0 * (3.0 * m - (VOSK_FIR_TAPS - 1) / 2.0) / FS);
			double e = fabs(out_a[m] - ideal);
			if (e > maxerr) maxerr = e;
		}
		printf("4. clicks: 1 kHz in 20 ms frames, max deviation from ideal sine %.1f LSB (%.1f dB re amplitude)  -> %s\n",
			   maxerr, 20.0 * log10(maxerr / amp + 1e-12), maxerr < 4.0 ? "PASS" : "FAIL");
		fail |= maxerr >= 4.0;
	}

	printf("old 13-tap filter (comparison): 9 kHz %.1f dB, 12 kHz %.1f dB, 16 kHz %.1f dB, 20 kHz %.1f dB, 7 kHz %+.1f dB\n",
		   old_gain_db(9000, amp), old_gain_db(12000, amp), old_gain_db(16000, amp), old_gain_db(20000, amp),
		   old_gain_db(7000, amp));
	printf("RESULT: %s\n", fail ? "FAIL" : "PASS");
	return fail;
}
