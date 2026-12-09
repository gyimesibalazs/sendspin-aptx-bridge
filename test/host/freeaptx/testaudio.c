#include "testaudio.h"

#include <math.h>

#define SECONDS(s) ((size_t)((s) * TESTAUDIO_RATE))

/* Section lengths in frames. */
#define SWEEP_FRAMES   SECONDS(2.0)
#define NOISE_FRAMES   SECONDS(1.0)
#define SILENCE_FRAMES SECONDS(0.5)
#define EDGES_FRAMES   SECONDS(0.5)
#define TONES_FRAMES   SECONDS(1.0)

static uint32_t rng_state;

static uint32_t rng_next(void)
{
    /* xorshift32: fixed seed, identical sequence on every run. */
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

static int16_t clamp16(double v)
{
    if (v > 32767.0)
        return 32767;
    if (v < -32768.0)
        return -32768;
    return (int16_t)lrint(v);
}

size_t testaudio_frames(void)
{
    const size_t n = SWEEP_FRAMES + NOISE_FRAMES + SILENCE_FRAMES + EDGES_FRAMES + TONES_FRAMES;
    return n - n % 4;
}

void testaudio_fill(int16_t *pcm)
{
    const size_t total = testaudio_frames();
    const double two_pi = 6.283185307179586;
    size_t i, f = 0;

    rng_state = 0x12345678u;

    /* Log sweep 20 Hz -> 20 kHz. Left near full scale, right lower and phase shifted. */
    {
        const double f0 = 20.0, f1 = 20000.0;
        const double T = (double)SWEEP_FRAMES / TESTAUDIO_RATE;
        const double k = log(f1 / f0);
        for (i = 0; i < SWEEP_FRAMES; i++, f++) {
            const double t = (double)i / TESTAUDIO_RATE;
            const double phase = two_pi * f0 * T / k * (exp(t / T * k) - 1.0);
            pcm[2 * f + 0] = clamp16(32000.0 * sin(phase));
            pcm[2 * f + 1] = clamp16(16000.0 * sin(phase + 1.0));
        }
    }

    /* White noise: full-range uniform on the left, -12 dB on the right. */
    for (i = 0; i < NOISE_FRAMES; i++, f++) {
        pcm[2 * f + 0] = (int16_t)(rng_next() >> 16);
        pcm[2 * f + 1] = (int16_t)((int16_t)(rng_next() >> 16) / 4);
    }

    /* Digital silence. */
    for (i = 0; i < SILENCE_FRAMES; i++, f++) {
        pcm[2 * f + 0] = 0;
        pcm[2 * f + 1] = 0;
    }

    /* Full-scale edges. */
    for (i = 0; i < EDGES_FRAMES; i++, f++) {
        const size_t quarter = EDGES_FRAMES / 4;
        int16_t l, r;
        if (i < quarter) {
            /* Rail-to-rail square waves with a period that keeps changing. */
            const size_t half_period = 1 + (i / 512) % 32;
            l = ((i / half_period) & 1) ? INT16_MIN : INT16_MAX;
            r = (i & 1) ? INT16_MIN : INT16_MAX; /* Nyquist */
        } else if (i < 2 * quarter) {
            /* DC at both rails, swapped halfway. */
            l = (i < quarter + quarter / 2) ? INT16_MAX : INT16_MIN;
            r = (i < quarter + quarter / 2) ? INT16_MIN : INT16_MAX;
        } else if (i < 3 * quarter) {
            /* Single-sample impulses on silence. */
            l = (i % 441 == 0) ? INT16_MAX : 0;
            r = (i % 441 == 220) ? INT16_MIN : 0;
        } else {
            /* Rail-to-rail steps every 100 frames. */
            l = ((i / 100) & 1) ? INT16_MIN : INT16_MAX;
            r = ((i / 100) & 1) ? INT16_MAX : INT16_MIN;
        }
        pcm[2 * f + 0] = l;
        pcm[2 * f + 1] = r;
    }

    /* Two tones plus +-2 LSB noise, then whatever is left of the length. */
    for (; f < total; f++) {
        const double t = (double)(f) / TESTAUDIO_RATE;
        const int noise_l = (int)(rng_next() % 5) - 2;
        const int noise_r = (int)(rng_next() % 5) - 2;
        pcm[2 * f + 0] = clamp16(12000.0 * sin(two_pi * 1000.0 * t) + 6000.0 * sin(two_pi * 13000.0 * t) + noise_l);
        pcm[2 * f + 1] = clamp16(9000.0 * sin(two_pi * 440.0 * t) + 3000.0 * sin(two_pi * 17500.0 * t) + noise_r);
    }
}
