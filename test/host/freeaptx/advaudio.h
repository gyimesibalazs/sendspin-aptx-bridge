/*
 * Adversarial stereo test signal for the aptX encoder comparisons: a
 * deterministic, endless sequence of segments chosen to drive the encoder
 * state to its limits (full-scale square waves of many periods, sample-rate
 * alternation between the rails, full-scale white noise, long silence
 * followed by single impulses, DC at and near the rails, overdriven
 * sweeps, rapid random switching between extremes, LSB-level noise).
 * Segment order, lengths and parameters come from a seeded generator.
 */

#ifndef ADVAUDIO_H
#define ADVAUDIO_H

#include <stddef.h>
#include <stdint.h>

#define ADVAUDIO_RATE 44100

struct advaudio {
    uint32_t rng;
    unsigned segment;     /* index into the segment kinds, cycles */
    size_t left;          /* frames left in the current segment */
    size_t pos;           /* frames into the current segment */
    int32_t a, b, c;      /* per-segment parameters */
    double phase, step, step_mul;
    int wide;             /* 24-bit output: use the full 24-bit range */
};

void advaudio_init(struct advaudio *g, uint32_t seed, int wide);

/* 16-bit interleaved stereo. */
void advaudio_fill16(struct advaudio *g, int16_t *pcm, size_t frames);

/*
 * 24-bit interleaved stereo in int32_t (sign-extended). With wide = 0 these
 * are the 16-bit values shifted left by 8 plus random low bytes on some
 * segments; with wide = 1 the extremes are the 24-bit rails.
 */
void advaudio_fill24(struct advaudio *g, int32_t *pcm, size_t frames);

uint32_t advaudio_rand(struct advaudio *g);

#endif
