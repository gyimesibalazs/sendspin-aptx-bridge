/*
 * Stage wrappers around the unmodified libfreeaptx (see unit_wrap.h). The
 * library source is included as is; its public symbols are renamed by the
 * build (REF_RENAMES) so it can be linked next to the fast encoder.
 */

#include "freeaptx.c"

#include <string.h>

#include "unit_wrap.h"

int32_t ru_qmf(const int32_t sig[16], int which)
{
    struct aptx_filter_signal s;
    memset(&s, 0, sizeof(s));
    memcpy(s.buffer, sig, 16 * sizeof(int32_t));
    s.pos = 0;
    return aptx_qmf_convolution(&s, which < 2 ? aptx_qmf_outer_coeffs[which] : aptx_qmf_inner_coeffs[which - 2], 23);
}

int32_t ru_bin_search(int32_t value, int32_t factor, int hd, int subband)
{
    const struct aptx_tables *t = &all_tables[hd][subband];
    return aptx_bin_search(value, factor, t->quantize_intervals, t->tables_size);
}

void ru_quantize(int32_t st[UNIT_QUANTIZE_WORDS], int32_t diff, int32_t dither, int32_t factor, int hd, int subband)
{
    struct aptx_quantize q;
    memcpy(&q, st, sizeof(q));
    aptx_quantize_difference(&q, diff, dither, factor, &all_tables[hd][subband]);
    memcpy(st, &q, sizeof(q));
}

void ru_process_subband(int32_t iq[UNIT_INVQ_WORDS], int32_t pred[UNIT_PRED_WORDS],
                        int32_t quantized_sample, int32_t dither, int hd, int subband)
{
    struct aptx_invert_quantize i;
    struct aptx_prediction p;
    memcpy(&i, iq, sizeof(i));
    memcpy(&p, pred, sizeof(p));
    aptx_process_subband(&i, &p, quantized_sample, dither, &all_tables[hd][subband]);
    memcpy(iq, &i, sizeof(i));
    memcpy(pred, &p, sizeof(p));
}

int ru_tables_size(int hd, int subband)
{
    return all_tables[hd][subband].tables_size;
}

int32_t ru_factor_max(int hd, int subband)
{
    return all_tables[hd][subband].factor_max;
}

int ru_prediction_order(int hd, int subband)
{
    return all_tables[hd][subband].prediction_order;
}

const int32_t *ru_quantize_dither_factors(int hd, int subband, int *count)
{
    /* The dither factor tables have one entry less than the interval tables in aptX HD. */
    *count = all_tables[hd][subband].tables_size - (hd ? 1 : 0);
    return all_tables[hd][subband].quantize_dither_factors;
}

size_t ru_struct_sizes(size_t *invq, size_t *pred)
{
    *invq = sizeof(struct aptx_invert_quantize);
    *pred = sizeof(struct aptx_prediction);
    return sizeof(struct aptx_quantize);
}
