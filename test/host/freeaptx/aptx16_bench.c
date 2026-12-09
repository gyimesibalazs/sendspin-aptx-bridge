/*
 * Informative host micro-benchmark: encode speed of aptx16_encode() as a
 * multiple of real time at 44.1 kHz. It never fails on speed; the numbers
 * only allow comparing builds on the same machine. Host speed says little
 * about the speed on the target.
 *
 * The binary is linked with --gc-sections and only calls the encoder, so
 * it also serves as a probe that the decoder is dropped at link time.
 *
 *   aptx16_bench [min_seconds]
 */

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "aptx16.h"
#include "testaudio.h"

/* Packet-sized input slices, as the firmware would feed the encoder. */
#define SLICE_FRAMES 256

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void bench(int hd, const int16_t *pcm, size_t frames, double min_seconds)
{
    const size_t cw = hd ? APTX16_HD_CODEWORD_BYTES : APTX16_CODEWORD_BYTES;
    uint8_t out[SLICE_FRAMES / 4 * APTX16_HD_CODEWORD_BYTES];
    struct aptx_context *ctx = aptx_init(hd);
    size_t encoded_frames = 0, pos, bytes = 0;
    unsigned checksum = 0;
    double t0, elapsed;

    if (!ctx) {
        fprintf(stderr, "aptx_init failed\n");
        exit(1);
    }

    t0 = now_s();
    do {
        for (pos = 0; pos + SLICE_FRAMES <= frames; pos += SLICE_FRAMES) {
            const size_t n = aptx16_encode(ctx, pcm + 2 * pos, SLICE_FRAMES, out, sizeof(out));
            bytes += n;
            checksum += out[0] + out[n - 1];
        }
        encoded_frames += pos;
        elapsed = now_s() - t0;
    } while (elapsed < min_seconds);

    aptx_finish(ctx);

    printf("%-8s %8.1f x realtime  (%.2f s audio in %.3f s, %zu bytes/codeword, %zu bytes out, check %u)\n",
           hd ? "aptX HD" : "aptX",
           ((double)encoded_frames / TESTAUDIO_RATE) / elapsed,
           (double)encoded_frames / TESTAUDIO_RATE, elapsed, cw, bytes, checksum);
}

int main(int argc, char *argv[])
{
    const double min_seconds = argc > 1 ? atof(argv[1]) : 1.0;
    const size_t frames = testaudio_frames();
    int16_t *pcm = malloc(frames * 2 * sizeof(*pcm));

    if (!pcm)
        return 1;
    testaudio_fill(pcm);

    bench(0, pcm, frames, min_seconds);
    bench(1, pcm, frames, min_seconds);

    free(pcm);
    return 0;
}
