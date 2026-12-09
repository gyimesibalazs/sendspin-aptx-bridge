/*
 * Encoder-only replacement for libfreeaptx, see aptx_enc_fast.c and the
 * component README. It implements the encoder part of the libfreeaptx API
 * declared in freeaptx.h (aptx_init, aptx_reset, aptx_finish, aptx_encode,
 * aptx_encode_finish) with a bit-identical output, and adds a 16-bit entry
 * point and a 24-bit one for samples in 32-bit integers. The decoder functions of freeaptx.h are not provided.
 *
 * Modified derivative of libfreeaptx, LGPL-2.1-or-later.
 */

#ifndef APTX_ENC_FAST_H
#define APTX_ENC_FAST_H

#include <stddef.h>
#include <stdint.h>

#include <freeaptx.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Encode interleaved 16-bit stereo PCM. Same contract as aptx16_encode():
 * whole codewords only, min(frames / 4, out_cap / codeword bytes)
 * codewords are encoded, the number of bytes written is returned. The
 * result is identical to aptx_encode() on the same audio zero-padded to
 * 24 bits.
 */
size_t aptx_fast_encode16(struct aptx_context *ctx, const int16_t *pcm, size_t frames,
                          uint8_t *out, size_t out_cap);

/*
 * Encode interleaved 24-bit stereo PCM in 32-bit integers (sign-extended,
 * -2^23 .. 2^23 - 1). Same contract as aptx_fast_encode16(); the result is
 * identical to aptx_encode() on the same audio packed as s24le.
 */
size_t aptx_fast_encode24(struct aptx_context *ctx, const int32_t *pcm, size_t frames,
                          uint8_t *out, size_t out_cap);

/*
 * Benchmark builds only (APTX_FAST_PROFILE defined, Xtensa): CPU cycles
 * spent per stage since start, summed over both channels.
 */
#define APTX_FAST_PROFILE_QMF        0  /* QMF analysis tree */
#define APTX_FAST_PROFILE_QUANTIZE   1  /* dither and quantisation of the 4 subbands */
#define APTX_FAST_PROFILE_PREDICTION 2  /* inverse quantisation and prediction */
#define APTX_FAST_PROFILE_STAGES     3
#if defined(APTX_FAST_PROFILE)
extern uint32_t aptx_fast_profile[APTX_FAST_PROFILE_STAGES];
#endif

#ifdef __cplusplus
}
#endif

#endif /* APTX_ENC_FAST_H */
