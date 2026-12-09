/*
 * aptx16: feed 16-bit (or 24-bit, aptx24_encode()) interleaved stereo PCM
 * into the aptX encoder.
 *
 * This file is project code, not part of libfreeaptx. It only uses the
 * public libfreeaptx API (freeaptx.h), which both encoder builds of the
 * component provide (see the component README).
 *
 * Each 16-bit sample is encoded as the 24-bit value sample * 2^8 (low byte
 * zero), which is exactly what a 16 -> 24 bit conversion with zero padding
 * produces, so the output is identical to running the stock encoder on the
 * same audio stored as s24le. The fast encoder takes the 16-bit samples
 * directly. With the unmodified libfreeaptx, which takes 24-bit
 * little-endian packed PCM (LLLRRR per frame) only, the samples are widened
 * in a small stack buffer (APTX16_CHUNK_FRAMES frames), never in a heap
 * buffer.
 *
 * Stream facts the caller needs:
 *
 * - One codeword encodes 4 stereo frames. A classic aptX codeword is 4 bytes
 *   (2 bytes left, 2 bytes right, each big-endian); an aptX HD codeword is
 *   6 bytes. Classic aptX is therefore 1 byte per stereo frame
 *   (352.8 kbit/s at 44.1 kHz), aptX HD 1.5 bytes per frame.
 *
 * - The encoder produces output from the very first codeword; there is no
 *   priming phase and no header. Decoded audio is delayed by
 *   APTX16_LATENCY_FRAMES frames relative to the input (QMF filter delay).
 *   This delay is the codec's algorithmic latency and is the value
 *   PipeWire reports as encoder delay.
 *
 * - "Autosync": the encoder forces the combined parity of every codeword
 *   so that exactly one codeword in every APTX16_SYNC_PERIOD_CODEWORDS has
 *   odd parity. Decoders use this pattern to find codeword boundaries.
 *   Nothing has to be done by the caller for this, but the encoder context
 *   must stay continuous across packets: never reset it between packets of
 *   one stream, only when a new stream starts (aptx_reset()). Packets must
 *   carry whole codewords.
 *
 * - aptx16_flush() is only for the end of a finite stream (tests, files):
 *   it pushes APTX16_FLUSH_CODEWORDS codewords of silence so the tail of
 *   the audio comes out of the filter delay, then resets the context. A
 *   live Bluetooth stream does not need it.
 */

#ifndef APTX16_H
#define APTX16_H

#include <stddef.h>
#include <stdint.h>

#include <freeaptx.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APTX16_FRAMES_PER_CODEWORD    4
#define APTX16_CODEWORD_BYTES         4   /* classic aptX */
#define APTX16_HD_CODEWORD_BYTES      6   /* aptX HD */
#define APTX16_LATENCY_FRAMES         90
#define APTX16_FLUSH_CODEWORDS        ((APTX16_LATENCY_FRAMES + 3) / 4)
#define APTX16_SYNC_PERIOD_CODEWORDS  8

/*
 * Frames widened per call into the unmodified library; the stack buffer is
 * 6 bytes per frame. Not used with the fast encoder.
 */
#ifndef APTX16_CHUNK_FRAMES
#define APTX16_CHUNK_FRAMES           32
#endif

/*
 * Encode interleaved 16-bit stereo PCM (L R L R ...).
 *
 * ctx     context from aptx_init(0) for aptX or aptx_init(1) for aptX HD
 * pcm     frames * 2 samples
 * frames  number of stereo frames; only whole groups of 4 are encoded, a
 *         remainder of 1-3 frames is ignored (the caller should pass a
 *         multiple of 4)
 * out     output buffer for codewords
 * out_cap size of out in bytes
 *
 * Returns the number of bytes written to out. If out_cap is too small for
 * all input, as many whole codewords as fit are written; the number of
 * frames consumed is then (return value / codeword bytes) * 4.
 */
size_t aptx16_encode(struct aptx_context *ctx,
                     const int16_t *pcm,
                     size_t frames,
                     uint8_t *out,
                     size_t out_cap);

/*
 * Encode interleaved 24-bit stereo PCM held in 32-bit integers: each value
 * sign-extended, -2^23 .. 2^23 - 1, L R L R ... Same contract as
 * aptx16_encode(). The samples reach the encoder unchanged, so the output
 * is identical to the stock encoder fed the same audio as s24le; this is
 * the input for aptX HD from a 24-bit source. Values outside the 24-bit
 * range are not clipped here and must not be passed.
 */
size_t aptx24_encode(struct aptx_context *ctx,
                     const int32_t *pcm,
                     size_t frames,
                     uint8_t *out,
                     size_t out_cap);

/*
 * Finish a finite stream: write the remaining APTX16_FLUSH_CODEWORDS
 * codewords (encoded silence) and reset the context. Returns the number of
 * bytes written. If out_cap is too small the call writes what fits, does
 * not reset, and the next call continues; *done (may be NULL) reports
 * whether the flush is complete.
 */
size_t aptx16_flush(struct aptx_context *ctx, uint8_t *out, size_t out_cap, int *done);

#ifdef __cplusplus
}
#endif

#endif /* APTX16_H */
