/*
 * aptx16: feed 16-bit interleaved stereo PCM into the aptX encoder.
 * Project code, not part of libfreeaptx; see include/aptx16.h.
 *
 * With APTX16_FAST_ENCODER the encoder is fast/aptx_enc_fast.c, which takes
 * 16-bit samples directly. Otherwise it is the unmodified libfreeaptx, fed
 * through a small 24-bit staging buffer.
 */

#include "aptx16.h"

#if APTX16_FAST_ENCODER
#include "aptx_enc_fast.h"
#endif

size_t aptx16_encode(struct aptx_context *ctx,
                     const int16_t *pcm,
                     size_t frames,
                     uint8_t *out,
                     size_t out_cap)
{
#if APTX16_FAST_ENCODER
    return aptx_fast_encode16(ctx, pcm, frames, out, out_cap);
#else
    /* 24-bit LE packed stereo: 3 bytes per sample, 2 samples per frame. */
    unsigned char buf[APTX16_CHUNK_FRAMES * 6];
    size_t total = 0;

    frames -= frames % APTX16_FRAMES_PER_CODEWORD;

    while (frames > 0) {
        const size_t n = frames < APTX16_CHUNK_FRAMES ? frames : APTX16_CHUNK_FRAMES;
        const size_t in_bytes = n * 6;
        size_t i, used, written;

        for (i = 0; i < 2 * n; i++) {
            const uint16_t s = (uint16_t)pcm[i];
            buf[3 * i + 0] = 0;
            buf[3 * i + 1] = (unsigned char)(s & 0xFF);
            buf[3 * i + 2] = (unsigned char)(s >> 8);
        }

        used = aptx_encode(ctx, buf, in_bytes, out + total, out_cap - total, &written);
        total += written;
        if (used < in_bytes)
            break; /* output buffer full */

        pcm += 2 * n;
        frames -= n;
    }

    return total;
#endif
}

size_t aptx24_encode(struct aptx_context *ctx,
                     const int32_t *pcm,
                     size_t frames,
                     uint8_t *out,
                     size_t out_cap)
{
#if APTX16_FAST_ENCODER
    return aptx_fast_encode24(ctx, pcm, frames, out, out_cap);
#else
    /* 24-bit LE packed stereo, as aptx16_encode() but with all three bytes. */
    unsigned char buf[APTX16_CHUNK_FRAMES * 6];
    size_t total = 0;

    frames -= frames % APTX16_FRAMES_PER_CODEWORD;

    while (frames > 0) {
        const size_t n = frames < APTX16_CHUNK_FRAMES ? frames : APTX16_CHUNK_FRAMES;
        const size_t in_bytes = n * 6;
        size_t i, used, written;

        for (i = 0; i < 2 * n; i++) {
            const uint32_t s = (uint32_t)pcm[i];
            buf[3 * i + 0] = (unsigned char)(s & 0xFF);
            buf[3 * i + 1] = (unsigned char)((s >> 8) & 0xFF);
            buf[3 * i + 2] = (unsigned char)((s >> 16) & 0xFF);
        }

        used = aptx_encode(ctx, buf, in_bytes, out + total, out_cap - total, &written);
        total += written;
        if (used < in_bytes)
            break; /* output buffer full */

        pcm += 2 * n;
        frames -= n;
    }

    return total;
#endif
}

size_t aptx16_flush(struct aptx_context *ctx, uint8_t *out, size_t out_cap, int *done)
{
    size_t written = 0;
    const int complete = aptx_encode_finish(ctx, out, out_cap, &written);

    if (done)
        *done = complete;
    return written;
}
