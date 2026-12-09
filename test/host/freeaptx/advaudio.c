/*
 * Adversarial test signal, see advaudio.h.
 */

#include "advaudio.h"

#include <math.h>

enum {
    SEG_SQUARE,       /* full-scale square, half period a, channel phase offset b */
    SEG_ALTERNATE,    /* rails every sample, channels in opposite phase */
    SEG_NOISE,        /* full-scale white noise, independent or linked channels (a) */
    SEG_IMPULSE,      /* long silence, one full-scale impulse, silence */
    SEG_DC,           /* DC at or near the rails, steps */
    SEG_SWEEP,        /* overdriven sine sweep, clipped */
    SEG_SWITCH,       /* random runs of rail values with random lengths */
    SEG_LSB,          /* +-1 LSB noise and toggles around 0 or an offset */
    SEG_KINDS
};

uint32_t advaudio_rand(struct advaudio *g)
{
    uint32_t x = g->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g->rng = x;
    return x;
}

static size_t rand_range(struct advaudio *g, size_t lo, size_t hi)
{
    return lo + advaudio_rand(g) % (hi - lo + 1);
}

static void next_segment(struct advaudio *g)
{
    static const int32_t half_periods[] = { 1, 2, 3, 4, 5, 7, 8, 11, 13, 16, 22, 32, 50, 64, 100, 127, 220, 441, 1000 };

    g->segment = (g->segment + 1) % SEG_KINDS;
    g->pos = 0;
    g->a = g->b = g->c = 0;
    switch (g->segment) {
    case SEG_SQUARE:
        g->left = rand_range(g, ADVAUDIO_RATE / 2, 3 * ADVAUDIO_RATE);
        g->a = half_periods[advaudio_rand(g) % (sizeof(half_periods) / sizeof(half_periods[0]))];
        g->b = (int32_t)(advaudio_rand(g) % (2 * (uint32_t)g->a));
        break;
    case SEG_ALTERNATE:
        g->left = rand_range(g, ADVAUDIO_RATE / 4, 2 * ADVAUDIO_RATE);
        g->a = advaudio_rand(g) & 1;
        break;
    case SEG_NOISE:
        g->left = rand_range(g, ADVAUDIO_RATE / 2, 3 * ADVAUDIO_RATE);
        g->a = (int32_t)(advaudio_rand(g) % 3);
        break;
    case SEG_IMPULSE:
        g->a = (int32_t)rand_range(g, 2 * ADVAUDIO_RATE, 6 * ADVAUDIO_RATE); /* silence before */
        g->left = (size_t)g->a + rand_range(g, ADVAUDIO_RATE, 2 * ADVAUDIO_RATE);
        g->b = advaudio_rand(g) & 3;
        break;
    case SEG_DC:
        g->left = rand_range(g, ADVAUDIO_RATE / 2, 2 * ADVAUDIO_RATE);
        g->a = (int32_t)rand_range(g, 500, 9000); /* step length */
        break;
    case SEG_SWEEP:
        g->left = rand_range(g, ADVAUDIO_RATE, 3 * ADVAUDIO_RATE);
        g->phase = 0;
        g->step = 2.0 * M_PI * 20.0 / ADVAUDIO_RATE;
        g->step_mul = pow(22000.0 / 20.0, 1.0 / (double)g->left);
        g->a = (int32_t)rand_range(g, 1, 8); /* overdrive */
        break;
    case SEG_SWITCH:
        g->left = rand_range(g, ADVAUDIO_RATE / 2, 2 * ADVAUDIO_RATE);
        g->c = 0;
        break;
    case SEG_LSB:
    default:
        g->left = rand_range(g, ADVAUDIO_RATE / 4, ADVAUDIO_RATE);
        g->a = (advaudio_rand(g) & 1) ? 0 : (int32_t)(advaudio_rand(g) % 65536) - 32768;
        break;
    }
}

void advaudio_init(struct advaudio *g, uint32_t seed, int wide)
{
    g->rng = seed ? seed : 1;
    g->segment = SEG_KINDS - 1;
    g->wide = wide;
    next_segment(g);
}

/* One stereo frame, as values in [lo, hi] (the rails of the output width). */
static void frame(struct advaudio *g, int32_t lo, int32_t hi, int32_t *l, int32_t *r)
{
    const size_t i = g->pos;
    const int64_t span = (int64_t)hi - lo + 1;

    switch (g->segment) {
    case SEG_SQUARE:
        *l = ((i / (size_t)g->a) & 1) ? lo : hi;
        *r = (((i + (size_t)g->b) / (size_t)g->a) & 1) ? hi : lo;
        break;
    case SEG_ALTERNATE:
        *l = ((i + (size_t)g->a) & 1) ? lo : hi;
        *r = ((i + (size_t)g->a) & 1) ? hi : lo;
        break;
    case SEG_NOISE:
        *l = (int32_t)(lo + (int64_t)(advaudio_rand(g) % (uint32_t)span));
        if (g->a == 0)
            *r = (int32_t)(lo + (int64_t)(advaudio_rand(g) % (uint32_t)span));
        else if (g->a == 1)
            *r = *l;
        else
            *r = (int32_t)(hi - (*l - lo));
        break;
    case SEG_IMPULSE:
        *l = *r = 0;
        if (i == (size_t)g->a) {
            *l = (g->b & 1) ? lo : hi;
            *r = (g->b & 2) ? lo : hi;
        }
        break;
    case SEG_DC: {
        static const int kinds = 6;
        const unsigned k = (unsigned)((i / (size_t)g->a) * 2654435761u >> 7) % kinds;
        const int32_t levels[6] = { lo, hi, 0, hi / 2, -1, 1 };
        *l = levels[k];
        *r = levels[(k + 3) % kinds];
        break;
    }
    case SEG_SWEEP: {
        double v = sin(g->phase) * g->a * (double)hi;
        if (v > hi) v = hi;
        if (v < lo) v = lo;
        *l = (int32_t)v;
        *r = -*l > hi ? hi : -*l;
        g->phase += g->step;
        g->step *= g->step_mul;
        break;
    }
    case SEG_SWITCH:
        if (g->c == 0) {
            g->c = (int32_t)rand_range(g, 1, (advaudio_rand(g) & 1) ? 3 : 2000);
            g->b = (int32_t)(advaudio_rand(g) & 3);
        }
        g->c--;
        *l = (g->b & 1) ? lo : hi;
        *r = (g->b & 2) ? lo : hi;
        break;
    case SEG_LSB:
    default:
        *l = g->a + (int32_t)(advaudio_rand(g) % 3) - 1;
        *r = g->a + ((i & 1) ? 1 : -1);
        if (*r > hi) *r = hi;
        if (*l > hi) *l = hi;
        if (*l < lo) *l = lo;
        break;
    }

    g->pos++;
    if (--g->left == 0)
        next_segment(g);
}

void advaudio_fill16(struct advaudio *g, int16_t *pcm, size_t frames)
{
    size_t i;

    for (i = 0; i < frames; i++) {
        int32_t l, r;
        frame(g, -32768, 32767, &l, &r);
        pcm[2 * i] = (int16_t)l;
        pcm[2 * i + 1] = (int16_t)r;
    }
}

void advaudio_fill24(struct advaudio *g, int32_t *pcm, size_t frames)
{
    size_t i;

    for (i = 0; i < frames; i++) {
        int32_t l, r;
        if (g->wide) {
            frame(g, -(1 << 23), (1 << 23) - 1, &l, &r);
        } else {
            /* 16-bit shape with arbitrary low bytes (except on silence, which stays exact). */
            const int exact = g->segment == SEG_IMPULSE;
            frame(g, -32768, 32767, &l, &r);
            l = l * 256 + (exact ? 0 : (int32_t)(advaudio_rand(g) & 0xFF));
            r = r * 256 + (exact ? 0 : (int32_t)(advaudio_rand(g) & 0xFF));
        }
        pcm[2 * i] = l;
        pcm[2 * i + 1] = r;
    }
}
