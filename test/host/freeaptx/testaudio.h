/*
 * Deterministic 44.1 kHz stereo 16-bit test signal for the aptX tests.
 */

#ifndef TESTAUDIO_H
#define TESTAUDIO_H

#include <stddef.h>
#include <stdint.h>

#define TESTAUDIO_RATE 44100

/* Number of stereo frames testaudio_fill() produces (a multiple of 4). */
size_t testaudio_frames(void);

/*
 * Fill pcm (testaudio_frames() * 2 samples, interleaved L R) with:
 * logarithmic sine sweep, white noise, digital silence, full-scale edges
 * (square waves, DC at both rails, single-sample impulses) and a two-tone
 * signal with low-level noise.
 */
void testaudio_fill(int16_t *pcm);

#endif
