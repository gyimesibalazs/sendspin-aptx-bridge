/*
 * Stage wrappers around the fast encoder (see unit_wrap.h). The encoder
 * source is included so its static stages can be called one by one. The
 * subband-specific wrappers dispatch to calls with constant table
 * arguments, as in the encoder itself.
 */

#include "aptx_enc_fast.c"

#include <string.h>

#include "unit_wrap.h"

void fu_qmf_pair(const int32_t sig0[16], const int32_t sig1[16], int bank, int32_t out[2])
{
    struct qmf_line s0, s1;
    memset(&s0, 0, sizeof(s0));
    memset(&s1, 0, sizeof(s1));
    memcpy(s0.buffer, sig0, 16 * sizeof(int32_t));
    memcpy(s1.buffer, sig1, 16 * sizeof(int32_t));
    qmf_convolution_pair(&s0.buffer[s0.pos], &s1.buffer[s1.pos], qmf_coeffs[bank], out);
}

int32_t fu_bin_search(int32_t value, int32_t factor, int hd, int subband)
{
    const struct aptx_tables *t = &all_tables[hd][subband];
    return bin_search(value, factor * 256, t->quantize_intervals, t->tables_size);
}

void fu_quantize(int32_t st[UNIT_QUANTIZE_WORDS], int32_t diff, int32_t dither, int32_t factor, int hd, int subband)
{
    struct quantize_state q;
    memcpy(&q, st, sizeof(q));
    quantize_difference(&q, diff, dither, factor, &all_tables[hd][subband]);
    memcpy(st, &q, sizeof(q));
}

FAST_INLINE void process_const(struct invert_quantize_state *i, struct prediction_state *p,
                               int32_t qs, int32_t dither, int hd, int subband)
{
    static const int order[NB_SUBBANDS] = { 24, 12, 6, 12 };
    struct aptx_tables t = all_tables[hd][subband];
    t.prediction_order = order[subband];
    process_subband(i, p, qs, dither, &t);
}

void fu_process_subband(int32_t iq[UNIT_INVQ_WORDS], int32_t pred[UNIT_PRED_WORDS],
                        int32_t quantized_sample, int32_t dither, int hd, int subband)
{
    struct invert_quantize_state i;
    struct prediction_state p;
    memcpy(&i, iq, sizeof(i));
    memcpy(&p, pred, sizeof(p));
    switch (hd * 4 + subband) {
    case 0: process_const(&i, &p, quantized_sample, dither, 0, 0); break;
    case 1: process_const(&i, &p, quantized_sample, dither, 0, 1); break;
    case 2: process_const(&i, &p, quantized_sample, dither, 0, 2); break;
    case 3: process_const(&i, &p, quantized_sample, dither, 0, 3); break;
    case 4: process_const(&i, &p, quantized_sample, dither, 1, 0); break;
    case 5: process_const(&i, &p, quantized_sample, dither, 1, 1); break;
    case 6: process_const(&i, &p, quantized_sample, dither, 1, 2); break;
    default: process_const(&i, &p, quantized_sample, dither, 1, 3); break;
    }
    memcpy(iq, &i, sizeof(i));
    memcpy(pred, &p, sizeof(p));
}

int32_t fu_mul_round23(int32_t d, int32_t qdf)
{
    return mul_round23(d, qdf);
}

int32_t fu_round_hi_plus(int32_t m, int32_t a, int32_t b)
{
    return round_hi_plus(m, a, b);
}

size_t fu_struct_sizes(size_t *invq, size_t *pred)
{
    *invq = sizeof(struct invert_quantize_state);
    *pred = sizeof(struct prediction_state);
    return sizeof(struct quantize_state);
}
