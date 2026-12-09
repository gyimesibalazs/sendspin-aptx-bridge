/*
 * Long-stream comparison of the fast encoder (components/freeaptx/fast)
 * with the unmodified libfreeaptx, both linked into this program (the
 * library is built a second time with its public symbols renamed to
 * ref_*).
 *
 * One context of each runs through minutes of the adversarial signal
 * (advaudio.h) without being reset, so any divergence of the internal state
 * (filters, predictors, quantiser adaptation, sync position) shows up in a
 * later codeword even if it does not change the current one. The stream is
 * fed in irregular chunks, partly with short output buffers, and switches
 * between the 16-bit entry point (aptx16_encode), the 24-bit byte API
 * (aptx_encode) and the 24-bit sample API (aptx24_encode, int32_t samples
 * as the bridge's 24-bit pipe holds them), the 24-bit ones with arbitrary
 * low bytes and 24-bit rails, on the same context. Resets and partial flushes happen at a few points. Every chunk's
 * output is compared byte for byte.
 *
 *   aptx_fast_stream [--hd] <seconds>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "advaudio.h"
#include "aptx16.h"

/* The reference library, symbols renamed at compile time (see CMakeLists.txt). */
struct aptx_context *ref_aptx_init(int hd);
void ref_aptx_reset(struct aptx_context *ctx);
void ref_aptx_finish(struct aptx_context *ctx);
size_t ref_aptx_encode(struct aptx_context *ctx, const unsigned char *input, size_t input_size,
                       unsigned char *output, size_t output_size, size_t *written);
int ref_aptx_encode_finish(struct aptx_context *ctx, unsigned char *output, size_t output_size,
                           size_t *written);

#define MAX_CHUNK 4096 /* frames */

static size_t pack24(const int32_t *pcm, size_t samples, unsigned char *out)
{
    size_t i;
    for (i = 0; i < samples; i++) {
        const uint32_t u = (uint32_t)pcm[i];
        out[3 * i + 0] = (unsigned char)(u & 0xFF);
        out[3 * i + 1] = (unsigned char)((u >> 8) & 0xFF);
        out[3 * i + 2] = (unsigned char)((u >> 16) & 0xFF);
    }
    return 3 * samples;
}

static int compare(const unsigned char *a, const unsigned char *b, size_t n, size_t cw,
                   unsigned long long codeword_base, const char *what)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            fprintf(stderr, "FAIL (%s): first difference at codeword %llu: %02x vs %02x\n",
                    what, codeword_base + i / cw, a[i], b[i]);
            return 1;
        }
    }
    return 0;
}

int main(int argc, char *argv[])
{
    static int16_t pcm16[2 * MAX_CHUNK];
    static int32_t pcm24[2 * MAX_CHUNK];
    static unsigned char bytes24[6 * MAX_CHUNK];
    static unsigned char out_fast[MAX_CHUNK / 4 * 6 + 64], out_ref[MAX_CHUNK / 4 * 6 + 64];
    struct advaudio g16, g24;
    struct aptx_context *fast, *ref;
    int hd = 0, argi = 1;
    size_t cw, total, pos = 0;
    unsigned long long codewords = 0, chunks16 = 0, chunks24 = 0, chunks32 = 0, short_calls = 0, resets = 0, flushes = 0;
    uint32_t rng = 0xA5A5F00Du;

    if (argc > 1 && strcmp(argv[1], "--hd") == 0) {
        hd = 1;
        argi++;
    }
    if (argc - argi != 1) {
        fprintf(stderr, "usage: %s [--hd] <seconds>\n", argv[0]);
        return 2;
    }
    total = (size_t)(atof(argv[argi]) * ADVAUDIO_RATE);
    cw = hd ? APTX16_HD_CODEWORD_BYTES : APTX16_CODEWORD_BYTES;

    advaudio_init(&g16, hd ? 0xBEEF0011u : 0xBEEF0001u, 0);
    advaudio_init(&g24, hd ? 0xBEEF0012u : 0xBEEF0002u, 0);
    fast = aptx_init(hd);
    ref = ref_aptx_init(hd);
    if (!fast || !ref)
        return 1;

    while (pos < total) {
        size_t frames, cap, w_fast, w_ref, used;
        uint32_t r;

        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        r = rng;

        /* Mostly packet-sized chunks, sometimes tiny, sometimes large. */
        switch (r % 8) {
        case 0: frames = 4 * (1 + (r >> 8) % 4); break;
        case 1: frames = 4 * (1 + (r >> 8) % (MAX_CHUNK / 4)); break;
        default: frames = 4 * (1 + (r >> 8) % 300); break;
        }
        cap = frames / 4 * cw;
        if ((r >> 24) % 6 == 0 && frames >= 8) {
            cap = frames / 8 * cw + (r >> 4) % cw; /* short output, with stray bytes */
            short_calls++;
        }

        if ((r >> 20) % 16 < 5) {
            /* 24-bit byte API on the same contexts; low bytes and 24-bit rails reach the filter. */
            if ((r >> 12) % 64 == 0)
                g24.wide = !g24.wide;
            advaudio_fill24(&g24, pcm24, frames);
            pack24(pcm24, 2 * frames, bytes24);
            if ((r >> 20) % 16 == 0) {
                used = aptx_encode(fast, bytes24, 6 * frames, out_fast, cap, &w_fast);
                if (ref_aptx_encode(ref, bytes24, 6 * frames, out_ref, cap, &w_ref) != used || w_fast != w_ref) {
                    fprintf(stderr, "FAIL: aptx_encode sizes differ (%zu/%zu bytes out)\n", w_fast, w_ref);
                    return 1;
                }
                if (compare(out_fast, out_ref, w_fast, cw, codewords, "24-bit bytes"))
                    return 1;
                chunks24++;
            } else {
                w_fast = aptx24_encode(fast, pcm24, frames, out_fast, cap);
                ref_aptx_encode(ref, bytes24, 6 * frames, out_ref, cap, &w_ref);
                if (w_fast != w_ref) {
                    fprintf(stderr, "FAIL: aptx24_encode wrote %zu bytes, reference %zu\n", w_fast, w_ref);
                    return 1;
                }
                if (compare(out_fast, out_ref, w_fast, cw, codewords, "24-bit samples"))
                    return 1;
                chunks32++;
            }
        } else {
            size_t i;
            advaudio_fill16(&g16, pcm16, frames);
            for (i = 0; i < 2 * frames; i++)
                pcm24[i] = (int32_t)pcm16[i] * 256;
            pack24(pcm24, 2 * frames, bytes24);
            w_fast = aptx16_encode(fast, pcm16, frames, out_fast, cap);
            ref_aptx_encode(ref, bytes24, 6 * frames, out_ref, cap, &w_ref);
            if (w_fast != w_ref) {
                fprintf(stderr, "FAIL: aptx16_encode wrote %zu bytes, reference %zu\n", w_fast, w_ref);
                return 1;
            }
            if (compare(out_fast, out_ref, w_fast, cw, codewords, "16-bit"))
                return 1;
            chunks16++;
        }
        codewords += w_fast / cw;
        pos += w_fast / cw * 4;

        /* Rarely: flush (partially or fully) or reset, on both. */
        if (r % 4093 == 0) {
            int done_fast, done_ref;
            const size_t fcap = cw * (1 + (r >> 3) % 30);
            done_fast = aptx_encode_finish(fast, out_fast, fcap, &w_fast);
            done_ref = ref_aptx_encode_finish(ref, out_ref, fcap, &w_ref);
            if (done_fast != done_ref || w_fast != w_ref ||
                compare(out_fast, out_ref, w_fast, cw, codewords, "flush"))
                return 1;
            flushes++;
        } else if (r % 7919 == 0) {
            aptx_reset(fast);
            ref_aptx_reset(ref);
            resets++;
        }
    }

    /* Final flush in small pieces. */
    for (;;) {
        size_t w_fast, w_ref;
        const int done_fast = aptx_encode_finish(fast, out_fast, 2 * cw, &w_fast);
        const int done_ref = ref_aptx_encode_finish(ref, out_ref, 2 * cw, &w_ref);
        if (done_fast != done_ref || w_fast != w_ref ||
            compare(out_fast, out_ref, w_fast, cw, codewords, "final flush"))
            return 1;
        codewords += w_fast / cw;
        if (done_fast)
            break;
    }

    aptx_finish(fast);
    ref_aptx_finish(ref);

    printf("%s: %.1f s of audio, %llu codewords, %llu 16-bit, %llu 24-bit byte and %llu 24-bit sample chunks "
           "(%llu with short output), %llu partial flushes, %llu resets\n",
           hd ? "aptX HD" : "aptX", (double)pos / ADVAUDIO_RATE, codewords, chunks16, chunks24, chunks32,
           short_calls, flushes, resets);
    printf("PASS: identical to libfreeaptx\n");
    return 0;
}
