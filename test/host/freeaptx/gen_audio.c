/*
 * Write the test signal twice: as s16le (input for aptx16_encode) and as
 * s24le with the 16-bit value in the upper two bytes (input for the stock
 * freeaptxenc).
 *
 *   gen_audio <out.s16le> <out.s24le>
 */

#include <stdio.h>
#include <stdlib.h>

#include "testaudio.h"

int main(int argc, char *argv[])
{
    FILE *f16, *f24;
    int16_t *pcm;
    size_t frames, i;

    if (argc != 3) {
        fprintf(stderr, "usage: %s <out.s16le> <out.s24le>\n", argv[0]);
        return 2;
    }

    frames = testaudio_frames();
    pcm = malloc(frames * 2 * sizeof(*pcm));
    if (!pcm)
        return 1;
    testaudio_fill(pcm);

    f16 = fopen(argv[1], "wb");
    f24 = fopen(argv[2], "wb");
    if (!f16 || !f24) {
        perror("fopen");
        return 1;
    }

    for (i = 0; i < frames * 2; i++) {
        const uint16_t s = (uint16_t)pcm[i];
        const unsigned char b16[2] = { (unsigned char)(s & 0xFF), (unsigned char)(s >> 8) };
        const unsigned char b24[3] = { 0, (unsigned char)(s & 0xFF), (unsigned char)(s >> 8) };
        if (fwrite(b16, 1, 2, f16) != 2 || fwrite(b24, 1, 3, f24) != 3) {
            perror("fwrite");
            return 1;
        }
    }

    if (fclose(f16) || fclose(f24)) {
        perror("fclose");
        return 1;
    }
    printf("%zu stereo frames (%.2f s at %d Hz)\n", frames, (double)frames / TESTAUDIO_RATE, TESTAUDIO_RATE);
    free(pcm);
    return 0;
}
