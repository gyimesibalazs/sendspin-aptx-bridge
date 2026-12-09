/*
 * Test signal generator for the A2DP proof of concept: writes 44.1 kHz
 * stereo PCM into the audio pipe, blocking while the pipe is full, so the
 * stream task sets the pace.
 *
 * Signals (all generated, deterministic):
 *   tone    1 kHz sine at -12 dBFS, both channels. A steady tone makes every
 *           dropout or click easy to hear.
 *   music   a 16-second loop of eight strummed chords with a bass note, each
 *           note with a few harmonics and a decaying envelope, panned slowly
 *           between left and right. Decays and the pan reveal gaps, level
 *           jumps and a swapped or missing channel.
 *   silence digital zero (the pipe still flows, so this is not an underrun).
 *
 * Oscillators are 32-bit phase accumulators over a sine table with linear
 * interpolation: cheap enough to run beside the Bluetooth stack on core 0.
 */

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "poc_gen.h"

static const char *TAG = "poc_gen";

#define RATE          44100.0f
#define TABLE_BITS    12
#define TABLE_SIZE    (1u << TABLE_BITS)
#define BLOCK_FRAMES  256
#define TONE_HZ       1000.0f
#define TONE_AMP      8231.0f        /* 32767 * 10^(-12/20) */

#define CHORD_SECONDS 2.0f
#define N_CHORDS      8
#define N_VOICES      4              /* three chord tones and a bass note */
#define STRUM_SECONDS 0.06f
#define PAN_SECONDS   12.0f

typedef struct {
    uint32_t phase;
    uint32_t inc;
    float amp;          /* current envelope value */
    float decay;        /* per-sample factor after the attack */
    float attack_step;  /* per-sample increase during the attack */
    float peak;
    int32_t start_in;   /* samples until the note starts */
    bool attacking;
} voice_t;

static float s_table[TABLE_SIZE + 1];
static audio_pipe_t *s_pipe;
static volatile poc_gen_mode_t s_mode = POC_GEN_MUSIC;

/* MIDI note numbers: C, Am, F, G, Em, Am, Dm, G; bass one or two octaves down. */
static const uint8_t s_chords[N_CHORDS][N_VOICES] = {
    { 60, 64, 67, 36 }, { 57, 60, 64, 45 }, { 53, 57, 60, 41 }, { 55, 59, 62, 43 },
    { 52, 55, 59, 40 }, { 57, 60, 64, 45 }, { 50, 53, 57, 38 }, { 55, 59, 62, 43 },
};

static inline float osc(uint32_t phase)
{
    uint32_t idx = phase >> (32 - TABLE_BITS);
    float frac = (float)((phase >> (32 - TABLE_BITS - 16)) & 0xFFFFu) * (1.0f / 65536.0f);
    float a = s_table[idx];
    return a + (s_table[idx + 1] - a) * frac;
}

static uint32_t hz_to_inc(float hz)
{
    return (uint32_t)((double)hz / RATE * 4294967296.0);
}

static float midi_hz(int note)
{
    return 440.0f * powf(2.0f, (float)(note - 69) / 12.0f);
}

static void strike(voice_t *v, int note, float delay_s, bool bass)
{
    v->phase = 0;
    v->inc = hz_to_inc(midi_hz(note));
    v->amp = 0.0f;
    v->peak = bass ? 0.16f : 0.11f;
    v->attack_step = v->peak / (0.004f * RATE);
    v->decay = expf(-1.0f / ((bass ? 1.6f : 0.9f) * RATE));
    v->start_in = (int32_t)(delay_s * RATE);
    v->attacking = true;
}

static void release(voice_t *v)
{
    v->attacking = false;
    v->start_in = 0;
    v->decay = expf(-1.0f / (0.05f * RATE));
}

static inline float voice_next(voice_t *v)
{
    if (v->start_in > 0) {
        v->start_in--;
        return 0.0f;
    }
    if (v->amp < 1e-5f && !v->attacking) {
        return 0.0f;
    }
    if (v->attacking) {
        v->amp += v->attack_step;
        if (v->amp >= v->peak) {
            v->amp = v->peak;
            v->attacking = false;
        }
    } else {
        v->amp *= v->decay;
    }
    float s = osc(v->phase) + 0.4f * osc(v->phase * 2u) + 0.15f * osc(v->phase * 3u);
    v->phase += v->inc;
    return v->amp * s;
}

static inline int16_t clip16(float x)
{
    if (x > 32767.0f) {
        return 32767;
    }
    if (x < -32768.0f) {
        return -32768;
    }
    return (int16_t)lrintf(x);
}

static void gen_task(void *arg)
{
    (void)arg;
    static int16_t buf[BLOCK_FRAMES * 2];
    voice_t bank[2][N_VOICES];
    memset(bank, 0, sizeof(bank));

    uint32_t tone_phase = 0;
    const uint32_t tone_inc = hz_to_inc(TONE_HZ);
    const uint32_t chord_len = (uint32_t)(CHORD_SECONDS * RATE);
    const uint32_t pan_inc = hz_to_inc(1.0f / PAN_SECONDS);
    uint32_t pan_phase = 0;
    uint32_t t_in_chord = chord_len;  /* strike the first chord at once */
    unsigned chord = N_CHORDS - 1;
    unsigned cur = 0;
    poc_gen_mode_t last_mode = s_mode;

    for (;;) {
        poc_gen_mode_t mode = s_mode;
        if (mode != last_mode) {
            ESP_LOGI(TAG, "signal: %s", poc_gen_mode_name(mode));
            last_mode = mode;
            t_in_chord = chord_len;
        }

        if (mode == POC_GEN_TONE) {
            for (unsigned i = 0; i < BLOCK_FRAMES; i++) {
                int16_t v = clip16(TONE_AMP * osc(tone_phase));
                tone_phase += tone_inc;
                buf[2 * i] = v;
                buf[2 * i + 1] = v;
            }
        } else if (mode == POC_GEN_MUSIC) {
            /* equal-power pan, updated once per block */
            float pan = 0.5f + 0.4f * osc(pan_phase);
            pan_phase += pan_inc * BLOCK_FRAMES;
            float gl = cosf(pan * (float)M_PI_2) * 32767.0f * 1.41421356f;
            float gr = sinf(pan * (float)M_PI_2) * 32767.0f * 1.41421356f;

            for (unsigned i = 0; i < BLOCK_FRAMES; i++) {
                if (t_in_chord >= chord_len) {
                    t_in_chord = 0;
                    chord = (chord + 1) % N_CHORDS;
                    for (unsigned k = 0; k < N_VOICES; k++) {
                        release(&bank[cur][k]);
                    }
                    cur ^= 1u;
                    for (unsigned k = 0; k < N_VOICES; k++) {
                        bool bass = (k == N_VOICES - 1);
                        strike(&bank[cur][k], s_chords[chord][k], bass ? 0.0f : STRUM_SECONDS * (float)k, bass);
                    }
                }
                t_in_chord++;
                float mix = 0.0f;
                for (unsigned b = 0; b < 2; b++) {
                    for (unsigned k = 0; k < N_VOICES; k++) {
                        mix += voice_next(&bank[b][k]);
                    }
                }
                buf[2 * i] = clip16(mix * gl * 0.5f);
                buf[2 * i + 1] = clip16(mix * gr * 0.5f);
            }
        } else {
            memset(buf, 0, sizeof(buf));
        }

        audio_pipe_write(s_pipe, buf, BLOCK_FRAMES, AUDIO_PIPE_WAIT_FOREVER);
    }
}

void poc_gen_start(audio_pipe_t *pipe, poc_gen_mode_t mode)
{
    for (unsigned i = 0; i <= TABLE_SIZE; i++) {
        s_table[i] = sinf(2.0f * (float)M_PI * (float)i / (float)TABLE_SIZE);
    }
    s_pipe = pipe;
    s_mode = mode;
    xTaskCreatePinnedToCore(gen_task, "poc_gen", 4096, NULL, 3, NULL, 0);
}

void poc_gen_set_mode(poc_gen_mode_t mode)
{
    s_mode = mode;
}

poc_gen_mode_t poc_gen_get_mode(void)
{
    return s_mode;
}

const char *poc_gen_mode_name(poc_gen_mode_t mode)
{
    switch (mode) {
    case POC_GEN_TONE:    return "tone";
    case POC_GEN_MUSIC:   return "music";
    case POC_GEN_SILENCE: return "silence";
    }
    return "?";
}
