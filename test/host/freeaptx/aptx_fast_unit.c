/*
 * Stage-level comparison of the fast encoder with the unmodified
 * libfreeaptx (see unit_wrap.h), on random and extreme inputs and states
 * that real audio rarely or never produces, within the value ranges the
 * encoder state can actually take (the invariants listed in
 * aptx_enc_fast.c):
 *
 * - QMF convolution with windows at the 24-bit rails, sign-aligned with the
 *   coefficients (largest possible sums), and random windows;
 * - binary search of the quantiser over the whole factor range;
 * - quantiser and inverse quantiser with rounding ties forced;
 * - adaptive predictor runs from random states, including all weights at
 *   their limit with history values aligned in sign, which makes the
 *   64-bit prediction sum exceed the 32-bit range the original truncates
 *   to;
 * - the narrowed rounding helpers against 64-bit formulas, ties included.
 *
 *   aptx_fast_unit [rounds]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "unit_wrap.h"

#define RD_MAX 131334144     /* largest |reconstructed_difference| */
#define W_MAX ((1 << 23) - 1) /* largest |d_weight| */
#define FACTOR_MAX 8208384   /* largest quantization_factor */

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;

static uint32_t rnd(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return (uint32_t)(rng_state >> 16);
}

/* Value in [lo, hi], biased towards the ends, zero and +-1. */
static int32_t pick(int32_t lo, int32_t hi)
{
    const uint32_t k = rnd() % 16;
    int32_t v;
    if (k == 0) return lo;
    if (k == 1) return hi;
    if (k == 2) v = 0;
    else if (k == 3) v = (rnd() & 1) ? 1 : -1;
    else if (k == 4) v = (rnd() & 1) ? lo + (int32_t)(rnd() % 4) : hi - (int32_t)(rnd() % 4);
    else return (int32_t)((int64_t)lo + (int64_t)(((uint64_t)rnd() << 16 ^ rnd()) % ((uint64_t)((int64_t)hi - lo) + 1)));
    return v < lo ? lo : (v > hi ? hi : v);
}

static int32_t any32(void)
{
    const uint32_t k = rnd() % 8;
    if (k == 0) return INT32_MIN;
    if (k == 1) return INT32_MAX;
    return (int32_t)rnd();
}

static int64_t rshift64(int64_t value, unsigned shift)
{
    const int64_t rounding = (int64_t)1 << (shift - 1);
    const int64_t mask = ((int64_t)1 << (shift + 1)) - 1;
    return ((value + rounding) >> shift) - ((value & mask) == rounding);
}

static unsigned long failures;

static void fail(const char *what, unsigned long round)
{
    if (failures++ < 20)
        fprintf(stderr, "FAIL: %s (round %lu)\n", what, round);
}

static const int32_t qmf_coeffs[4][16] = {
    { 730, -413, -9611, 43626, -121026, 269973, -585547, 2801966, 697128, -160481, 27611, 8478, -10043, 3511, 688, -897 },
    { -897, 688, 3511, -10043, 8478, 27611, -160481, 697128, 2801966, -585547, 269973, -121026, 43626, -9611, -413, 730 },
    { 1033, -584, -13592, 61697, -171156, 381799, -828088, 3962579, 985888, -226954, 39048, 11990, -14203, 4966, 973, -1268 },
    { -1268, 973, 4966, -14203, 11990, 39048, -226954, 985888, 3962579, -828088, 381799, -171156, 61697, -13592, -584, 1033 },
};

static void fill_window(int32_t sig[16], const int32_t *coeffs, uint32_t mode, int positive)
{
    int i;
    for (i = 0; i < 16; i++) {
        if (mode == 0) /* largest positive or negative sum */
            sig[i] = ((coeffs[i] >= 0) == positive) ? (1 << 23) - 1 : -(1 << 23);
        else if (mode == 1)
            sig[i] = (rnd() & 1) ? (1 << 23) - 1 : -(1 << 23);
        else if (mode == 2) /* 16-bit audio zero-padded */
            sig[i] = (int32_t)(int16_t)rnd() * 256;
        else
            sig[i] = pick(-(1 << 23), (1 << 23) - 1);
    }
}

static void test_qmf(unsigned long round)
{
    int32_t sig0[16], sig1[16], out[2];
    const int bank = (int)(rnd() & 1);

    fill_window(sig0, qmf_coeffs[2 * bank], rnd() % 4, (int)(round & 1));
    fill_window(sig1, qmf_coeffs[2 * bank + 1], rnd() % 4, (int)((round >> 1) & 1));
    fu_qmf_pair(sig0, sig1, bank, out);
    if (out[0] != ru_qmf(sig0, 2 * bank) || out[1] != ru_qmf(sig1, 2 * bank + 1))
        fail("qmf convolution", round);
}

static void test_bin_search(unsigned long round)
{
    const int hd = (int)(rnd() & 1), sb = (int)(rnd() % 4);
    const int32_t value = pick(0, (1 << 19) - 1), factor = pick(0, FACTOR_MAX);
    if (fu_bin_search(value, factor, hd, sb) != ru_bin_search(value, factor, hd, sb))
        fail("bin search", round);
}

static void test_quantize(unsigned long round)
{
    const int hd = (int)(rnd() & 1), sb = (int)(rnd() % 4);
    int32_t a[UNIT_QUANTIZE_WORDS] = { 0 }, b[UNIT_QUANTIZE_WORDS] = { 0 };
    const int32_t diff = pick(-(1 << 23), (1 << 23) - 1);
    const int32_t dither = any32();
    const int32_t factor = pick(0, FACTOR_MAX);

    fu_quantize(a, diff, dither, factor, hd, sb);
    ru_quantize(b, diff, dither, factor, hd, sb);
    if (memcmp(a, b, sizeof(a)) != 0)
        fail("quantize difference", round);
}

static void test_helpers(unsigned long round)
{
    int count, k;
    const int hd = (int)(rnd() & 1), sb = (int)(rnd() % 4);
    const int32_t *qdf = ru_quantize_dither_factors(hd, sb, &count);
    const int32_t f = qdf[rnd() % (uint32_t)count];
    int32_t d = pick(-(1 << 23), -1);
    int32_t m, a, b;

    /*
     * Force a rounding tie (product == 2^22 mod 2^23, so both parities of
     * bit 23 occur) when the factor allows it.
     */
    if ((rnd() & 1) && f != 0) {
        int32_t odd = f, sh = 0;
        while (!(odd & 1)) { odd >>= 1; sh++; }
        if (sh <= 22) {
            /* d * f == 2^22 (mod 2^23)  <=  d == 2^(22-sh) * odd^-1 (mod 2^(23-sh)) */
            uint32_t inv = (uint32_t)odd, mod = (uint32_t)1 << (23 - sh);
            uint32_t room;
            for (k = 0; k < 5; k++)
                inv *= 2u - (uint32_t)odd * inv;
            /* Smallest solution >= -2^23 (2^23 is a multiple of mod), plus a random multiple of mod. */
            d = (int32_t)((((uint32_t)1 << (22 - sh)) * inv) & (mod - 1)) - (1 << 23);
            room = (uint32_t)(-1 - d) / mod;
            d += (int32_t)(mod * (rnd() % (room + 1)));
        }
    }
    if (fu_mul_round23(d, f) != (int32_t)rshift64((int64_t)d * f, 23))
        fail("mul_round23", round);

    m = pick(-(1 << 23), (1 << 23) - 1);
    a = any32();
    b = pick(-(1 << 22) + 1, (1 << 22) - 1);
    if (rnd() % 4 == 0) { /* tie: low word of a * b == 2^31 */
        a = INT32_MIN;
        b = (int32_t)(rnd() % (1u << 21)) * 2 + 1;
        if (rnd() & 1) b = -b;
    }
    if (fu_round_hi_plus(m, a, b) != (int32_t)rshift64(((int64_t)m << 32) + (int64_t)a * b, 32))
        fail("round_hi_plus", round);
}

static void random_prediction_state(int32_t iq[UNIT_INVQ_WORDS], int32_t p[UNIT_PRED_WORDS], int hd, int sb)
{
    const int order = ru_prediction_order(hd, sb);
    const uint32_t mode = rnd() % 4;
    const int32_t s = (rnd() & 1) ? 1 : -1;
    int i;

    memset(p, 0, UNIT_PRED_WORDS * sizeof(int32_t));
    /* Layout of struct aptx_prediction. */
    p[0] = (rnd() & 1) ? 1 : -1;                    /* prev_sign */
    p[1] = (rnd() & 1) ? 1 : -1;
    p[2] = pick(-0x300000, 0x300000);               /* s_weight */
    p[3] = pick(-(0x3C0000 + 0x300000), 0x3C0000 + 0x300000);
    for (i = 0; i < 24; i++)                         /* d_weight */
        p[4 + i] = mode == 0 ? s * (W_MAX - (int32_t)(rnd() % 64)) : pick(-W_MAX, W_MAX);
    p[28] = (int32_t)(rnd() % (uint32_t)order);      /* pos */
    for (i = 0; i < 2 * order; i++)                  /* reconstructed_differences */
        p[29 + i] = mode == 0 ? s * (RD_MAX - (int32_t)(rnd() % 1024)) : pick(-RD_MAX, RD_MAX);
    p[77] = pick(-(1 << 23), (1 << 23) - 1);         /* previous_reconstructed_sample */
    p[78] = pick(-(1 << 23), (1 << 23) - 1);         /* predicted_difference */
    p[79] = pick(-(1 << 23), (1 << 23) - 1);         /* predicted_sample */

    iq[1] = pick(0, ru_factor_max(hd, sb));          /* factor_select */
    iq[0] = mode == 0 ? FACTOR_MAX - (int32_t)(rnd() % 1024) : pick(0, FACTOR_MAX);
    iq[2] = 0;
}

static void test_prediction(unsigned long round)
{
    const int hd = (int)(rnd() & 1), sb = (int)(rnd() % 4);
    const int size = ru_tables_size(hd, sb);
    int32_t iq_a[UNIT_INVQ_WORDS], iq_b[UNIT_INVQ_WORDS];
    int32_t p_a[UNIT_PRED_WORDS], p_b[UNIT_PRED_WORDS];
    int step;

    random_prediction_state(iq_a, p_a, hd, sb);
    memcpy(iq_b, iq_a, sizeof(iq_a));
    memcpy(p_b, p_a, sizeof(p_a));

    /* A short run from this state: the state must stay identical after every step. */
    for (step = 0; step < 8; step++) {
        const int32_t qs = (rnd() % 4 == 0) ? ((rnd() & 1) ? size - 2 : -(size - 1))
                                             : pick(-(size - 1), size - 2);
        const int32_t dither = any32();
        fu_process_subband(iq_a, p_a, qs, dither, hd, sb);
        ru_process_subband(iq_b, p_b, qs, dither, hd, sb);
        if (memcmp(iq_a, iq_b, sizeof(iq_a)) != 0 || memcmp(p_a, p_b, sizeof(p_a)) != 0) {
            fail("inverse quantisation and prediction", round);
            return;
        }
    }
}

int main(int argc, char *argv[])
{
    const unsigned long rounds = argc > 1 ? strtoul(argv[1], NULL, 0) : 2000000ul;
    size_t fq, fi, fp, rq, ri, rp;
    unsigned long r;

    fq = fu_struct_sizes(&fi, &fp);
    rq = ru_struct_sizes(&ri, &rp);
    if (fq != rq || fi != ri || fp != rp || fp != UNIT_PRED_WORDS * sizeof(int32_t)) {
        fprintf(stderr, "FAIL: state layouts differ\n");
        return 1;
    }

    for (r = 0; r < rounds; r++) {
        test_qmf(r);
        test_bin_search(r);
        test_quantize(r);
        test_helpers(r);
        if (r % 4 == 0)
            test_prediction(r);
    }

    if (failures) {
        fprintf(stderr, "%lu failures\n", failures);
        return 1;
    }
    printf("PASS: %lu rounds, all stages identical to libfreeaptx\n", rounds);
    return 0;
}
