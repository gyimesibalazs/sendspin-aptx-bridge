/*
 * Encode s16le stereo with aptx16_encode() and compare the result byte for
 * byte with a reference produced by the stock freeaptxenc from the same
 * audio padded to s24le.
 *
 * The input is fed in irregular chunk sizes, and some calls get an output
 * buffer that is too small, so the chunking and partial-output paths of
 * the wrapper are exercised. The end-of-stream flush is also done in small
 * pieces.
 *
 * With --s24 the input is s24le and goes through aptx_encode() (the
 * libfreeaptx byte API) instead, with the same irregular chunking. With
 * --s32 the s24le input is sign-extended into int32_t samples and goes
 * through aptx24_encode() (the path the bridge's 24-bit pipe uses).
 *
 *   aptx16_compare [--hd] [--s24|--s32] <in.s16le|in.s24le> <reference.aptx>
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aptx16.h"

static unsigned char *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long len;

    if (!f) {
        perror(path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc(len > 0 ? (size_t)len : 1);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        fprintf(stderr, "%s: read failed\n", path);
        fclose(f);
        free(buf);
        return NULL;
    }
    fclose(f);
    *size = (size_t)len;
    return buf;
}

static uint32_t rng_state = 0xC0FFEEu;

static uint32_t rng_next(void)
{
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

int main(int argc, char *argv[])
{
    int hd = 0, s24 = 0, s32 = 0, argi = 1;
    int32_t *pcm32 = NULL;
    unsigned char *raw16, *ref, *out;
    size_t raw16_size, ref_size, frames, cw, pos = 0, opos = 0, calls = 0, short_calls = 0;
    int16_t *pcm;
    struct aptx_context *ctx;
    size_t i;
    int done = 0;

    while (argi < argc && argv[argi][0] == '-') {
        if (strcmp(argv[argi], "--hd") == 0)
            hd = 1;
        else if (strcmp(argv[argi], "--s24") == 0)
            s24 = 1;
        else if (strcmp(argv[argi], "--s32") == 0)
            s24 = s32 = 1;
        else
            break;
        argi++;
    }
    if (argc - argi != 2) {
        fprintf(stderr, "usage: %s [--hd] [--s24] <in.s16le|in.s24le> <reference.aptx>\n", argv[0]);
        return 2;
    }

    raw16 = read_file(argv[argi], &raw16_size);
    ref = read_file(argv[argi + 1], &ref_size);
    if (!raw16 || !ref)
        return 1;

    frames = raw16_size / (s24 ? 6 : 4);
    pcm = malloc(frames * 2 * sizeof(*pcm) + 1);
    if (!pcm)
        return 1;
    if (!s24) {
        for (i = 0; i < frames * 2; i++)
            pcm[i] = (int16_t)(uint16_t)(raw16[2 * i] | (raw16[2 * i + 1] << 8));
    }
    if (s32) {
        pcm32 = malloc(frames * 2 * sizeof(*pcm32) + 1);
        if (!pcm32)
            return 1;
        for (i = 0; i < frames * 2; i++) {
            uint32_t u = (uint32_t)raw16[3 * i] | ((uint32_t)raw16[3 * i + 1] << 8) | ((uint32_t)raw16[3 * i + 2] << 16);
            pcm32[i] = (int32_t)(u << 8) >> 8;
        }
    }

    cw = hd ? APTX16_HD_CODEWORD_BYTES : APTX16_CODEWORD_BYTES;
    /* Room for the whole stream plus the flush tail, with slack to detect overruns. */
    out = malloc((frames / 4 + APTX16_FLUSH_CODEWORDS + 16) * cw);
    ctx = aptx_init(hd);
    if (!out || !ctx)
        return 1;

    while (pos < frames) {
        size_t chunk = 4 * (1 + rng_next() % 600);
        size_t cap, written;

        if (chunk > frames - pos)
            chunk = frames - pos;
        cap = (chunk / 4) * cw;
        if (rng_next() % 5 == 0 && chunk >= 8) {
            /* Output buffer too small: room for about half the codewords, plus a few stray bytes. */
            cap = (chunk / 8) * cw + rng_next() % cw;
            short_calls++;
        }

        if (s32) {
            written = aptx24_encode(ctx, pcm32 + 2 * pos, chunk, out + opos, cap);
        } else if (s24) {
            /* The byte API: 24 input bytes per codeword; may stop early on a short output. */
            const size_t used = aptx_encode(ctx, raw16 + 6 * pos, 6 * chunk, out + opos, cap, &written);
            if (used != written / cw * 24) {
                fprintf(stderr, "bad used=%zu written=%zu\n", used, written);
                return 1;
            }
        } else {
            written = aptx16_encode(ctx, pcm + 2 * pos, chunk, out + opos, cap);
        }
        if (written % cw != 0 || written > cap) {
            fprintf(stderr, "bad written=%zu cap=%zu\n", written, cap);
            return 1;
        }
        opos += written;
        pos += written / cw * APTX16_FRAMES_PER_CODEWORD;
        calls++;
    }

    /* Flush in pieces of up to 3 codewords. */
    while (!done) {
        const size_t cap = cw * (1 + rng_next() % 3);
        opos += aptx16_flush(ctx, out + opos, cap, &done);
    }
    aptx_finish(ctx);

    printf("%s%s: %zu frames, %zu encode calls (%zu with short output), %zu bytes out, reference %zu bytes\n",
 
           hd ? "aptX HD" : "aptX", s32 ? " (24-bit input, aptx24_encode)" : s24 ? " (24-bit input, aptx_encode)" : "",
           frames, calls, short_calls, opos, ref_size);

    if (opos != ref_size) {
        fprintf(stderr, "FAIL: length differs (%zu vs %zu)\n", opos, ref_size);
        return 1;
    }
    for (i = 0; i < opos; i++) {
        if (out[i] != ref[i]) {
            fprintf(stderr, "FAIL: first difference at byte %zu (codeword %zu): %02x vs %02x\n",
                    i, i / cw, out[i], ref[i]);
            return 1;
        }
    }
    printf("PASS: identical to stock freeaptxenc\n");

    free(out);
    free(pcm32);
    free(pcm);
    free(raw16);
    free(ref);
    return 0;
}
