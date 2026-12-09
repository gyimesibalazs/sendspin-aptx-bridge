/*
 * Stage-level wrappers for aptx_fast_unit: the same stage of the fast
 * encoder (fu_*, unit_fast.c) and of the unmodified libfreeaptx (ru_*,
 * unit_ref.c). State is passed as plain int32_t arrays in the layout both
 * implementations share for these structures.
 */

#ifndef UNIT_WRAP_H
#define UNIT_WRAP_H

#include <stddef.h>
#include <stdint.h>

#define UNIT_QUANTIZE_WORDS 3   /* quantized_sample, parity_change, error */
#define UNIT_INVQ_WORDS     3   /* quantization_factor, factor_select, reconstructed_difference */
#define UNIT_PRED_WORDS     80  /* struct aptx_prediction */

/* which: 0/1 outer filters, 2/3 inner filters; sig is the 16-sample window, oldest first. */
int32_t ru_qmf(const int32_t sig[16], int which);
/* Both filters of a pair (bank 0 outer, 1 inner): out[0] filter 0 on sig0, out[1] filter 1 on sig1. */
void fu_qmf_pair(const int32_t sig0[16], const int32_t sig1[16], int bank, int32_t out[2]);

int32_t fu_bin_search(int32_t value, int32_t factor, int hd, int subband);
int32_t ru_bin_search(int32_t value, int32_t factor, int hd, int subband);

void fu_quantize(int32_t st[UNIT_QUANTIZE_WORDS], int32_t diff, int32_t dither, int32_t factor, int hd, int subband);
void ru_quantize(int32_t st[UNIT_QUANTIZE_WORDS], int32_t diff, int32_t dither, int32_t factor, int hd, int subband);

void fu_process_subband(int32_t iq[UNIT_INVQ_WORDS], int32_t pred[UNIT_PRED_WORDS],
                        int32_t quantized_sample, int32_t dither, int hd, int subband);
void ru_process_subband(int32_t iq[UNIT_INVQ_WORDS], int32_t pred[UNIT_PRED_WORDS],
                        int32_t quantized_sample, int32_t dither, int hd, int subband);

/* Helpers of the fast encoder, checked against 64-bit formulas. */
int32_t fu_mul_round23(int32_t d, int32_t qdf);
int32_t fu_round_hi_plus(int32_t m, int32_t a, int32_t b);

/* Table facts for generating valid inputs (from the unmodified library). */
int ru_tables_size(int hd, int subband);
int32_t ru_factor_max(int hd, int subband);
int ru_prediction_order(int hd, int subband);
const int32_t *ru_quantize_dither_factors(int hd, int subband, int *count);

/* Structure sizes, to check the shared layout. */
size_t fu_struct_sizes(size_t *invq, size_t *pred);
size_t ru_struct_sizes(size_t *invq, size_t *pred);

#endif
