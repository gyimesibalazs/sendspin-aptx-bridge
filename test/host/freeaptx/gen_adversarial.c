/*
 * Write the adversarial test signal (advaudio.h) for the comparisons with
 * the stock freeaptxenc:
 *
 *   <out.s16le>  16-bit audio (input for aptx16_encode)
 *   <out.s24le>  the same audio zero-padded to 24 bits (input for freeaptxenc)
 *   <wide.s24le> true 24-bit audio: 16-bit shapes with arbitrary low bytes,
 *                then extremes at the 24-bit rails (input for aptx_encode
 *                and freeaptxenc)
 *
 *   gen_adversarial <seconds16> <seconds24> <out.s16le> <out.s24le> <wide.s24le>
 */

#include <stdio.h>
#include <stdlib.h>

#include "advaudio.h"

#define BLOCK 4096

static int put24(FILE *f, int32_t v)
{
    const uint32_t u = (uint32_t)v;
    const unsigned char b[3] = { (unsigned char)(u & 0xFF), (unsigned char)((u >> 8) & 0xFF),
                                 (unsigned char)((u >> 16) & 0xFF) };
    return fwrite(b, 1, 3, f) == 3;
}

int main(int argc, char *argv[])
{
    struct advaudio g;
    static int16_t pcm16[2 * BLOCK];
    static int32_t pcm24[2 * BLOCK];
    FILE *f16, *f24, *fw;
    size_t frames16, frames24, done, i;

    if (argc != 6) {
        fprintf(stderr, "usage: %s <seconds16> <seconds24> <out.s16le> <out.s24le> <wide.s24le>\n", argv[0]);
        return 2;
    }
    /* Whole codewords only, so the file comparisons need no tail handling. */
    frames16 = (size_t)(atof(argv[1]) * ADVAUDIO_RATE) / 4 * 4;
    frames24 = (size_t)(atof(argv[2]) * ADVAUDIO_RATE) / 4 * 4;

    f16 = fopen(argv[3], "wb");
    f24 = fopen(argv[4], "wb");
    fw = fopen(argv[5], "wb");
    if (!f16 || !f24 || !fw) {
        perror("fopen");
        return 1;
    }

    advaudio_init(&g, 0x5EED0001u, 0);
    for (done = 0; done < frames16; ) {
        const size_t n = frames16 - done < BLOCK ? frames16 - done : BLOCK;
        advaudio_fill16(&g, pcm16, n);
        for (i = 0; i < 2 * n; i++) {
            const uint16_t s = (uint16_t)pcm16[i];
            const unsigned char b16[2] = { (unsigned char)(s & 0xFF), (unsigned char)(s >> 8) };
            if (fwrite(b16, 1, 2, f16) != 2 || !put24(f24, (int32_t)pcm16[i] * 256)) {
                perror("fwrite");
                return 1;
            }
        }
        done += n;
    }

    /* First half: 16-bit shapes with arbitrary low bytes; second half: 24-bit rails. */
    advaudio_init(&g, 0x5EED0002u, 0);
    for (done = 0; done < frames24; ) {
        const size_t n = frames24 - done < BLOCK ? frames24 - done : BLOCK;
        if (done >= frames24 / 2 && !g.wide)
            advaudio_init(&g, 0x5EED0003u, 1);
        advaudio_fill24(&g, pcm24, n);
        for (i = 0; i < 2 * n; i++) {
            if (!put24(fw, pcm24[i])) {
                perror("fwrite");
                return 1;
            }
        }
        done += n;
    }

    if (fclose(f16) || fclose(f24) || fclose(fw)) {
        perror("fclose");
        return 1;
    }
    printf("%zu frames 16-bit (%.1f s), %zu frames 24-bit (%.1f s)\n",
           frames16, (double)frames16 / ADVAUDIO_RATE, frames24, (double)frames24 / ADVAUDIO_RATE);
    return 0;
}
