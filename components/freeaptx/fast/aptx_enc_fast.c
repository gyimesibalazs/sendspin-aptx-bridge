/*
 * aptX / aptX HD encoder, rewritten for 32-bit cores without a 64-bit add.
 *
 * Modified derivative of libfreeaptx (components/freeaptx/libfreeaptx),
 * which is:
 *
 * Open Source implementation of Audio Processing Technology codec (aptX)
 * Copyright (C) 2017       Aurelien Jacobs <aurel@gnuage.org>
 * Copyright (C) 2018-2020  Pali Rohár <pali.rohar@gmail.com>
 * Copyright (C) 2025       Hunter Wardlaw <wardlawhunter@gmail.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301 USA
 *
 * Changes against libfreeaptx: the encoder half only (no decoder), with
 * the same public encoder API (aptx_init, aptx_reset, aptx_finish,
 * aptx_encode, aptx_encode_finish) plus 16-bit and 24-bit (in 32-bit
 * integers) PCM entry points (aptx_fast_encode16, aptx_fast_encode24).
 * The tables are copied unchanged. The arithmetic is restructured so
 * that every 64-bit intermediate of the original is either computed exactly from 32-bit multiply-high / multiply-low pairs without a
 * per-term carry, or shown by a range argument to fit in 32 bits. Every
 * output value is identical to the original's; the reasoning is written
 * next to each changed computation. The host tests compare the bitstream
 * with the unmodified library.
 */

#include <stdint.h>
#include <stdlib.h>

#include <freeaptx.h>

#include "aptx_enc_fast.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof(*(a)))

#if defined(__GNUC__)
#define FAST_INLINE static inline __attribute__((always_inline))
#define NO_INLINE static __attribute__((noinline))
#define UNROLL_ALL _Pragma("GCC unroll 32")
#else
#define FAST_INLINE static inline
#define NO_INLINE static
#define UNROLL_ALL
#endif

/*
 * Optional cycle accounting by stage, for the on-target benchmark only
 * (built with APTX_FAST_PROFILE on Xtensa). Compiled out otherwise.
 */
#if defined(APTX_FAST_PROFILE) && defined(__XTENSA__)
uint32_t aptx_fast_profile[APTX_FAST_PROFILE_STAGES];
static inline uint32_t profile_now(void)
{
    uint32_t c;
    __asm__ volatile("rsr %0, ccount" : "=r"(c));
    return c;
}
#define PROFILE_START() uint32_t profile_t = profile_now()
#define PROFILE_MARK(stage) do { const uint32_t n_ = profile_now(); \
        aptx_fast_profile[stage] += n_ - profile_t; profile_t = n_; } while (0)
#else
#define PROFILE_START() do { } while (0)
#define PROFILE_MARK(stage) do { } while (0)
#endif

#define NB_CHANNELS 2
#define NB_SUBBANDS 4
#define FILTER_TAPS 16
#define LATENCY_SAMPLES 90

/*
 * Arithmetic helpers.
 *
 * mulsh(a, b) is the upper 32 bits of the 64-bit product, mull(a, b) the
 * lower 32 bits; both are single instructions on cores with a 32x32
 * multiplier (Xtensa MULSH / MULL). A 64-bit accumulation written in C
 * costs a carry test per term on such cores; the code below instead sums
 * high and low parts separately and resolves the carry once per sum.
 *
 * The scheme, used for every sum of products below: with p_i = a_i * b_i,
 * choose k so that b_i * 2^k fits in 32 bits. Then
 *     H = sum mulsh(a_i, b_i * 2^k) = sum floor(p_i / 2^(32-k))
 *     L = sum mull(a_i, b_i)         = sum p_i  (mod 2^32)
 *     P = sum (p_i mod 2^(32-k))     = L - H * 2^(32-k)  (mod 2^32)
 * and sum p_i = H * 2^(32-k) + P exactly, as long as the number of terms
 * times 2^(32-k) is at most 2^32 (P is then known exactly from its value
 * mod 2^32). P is non-negative.
 */
FAST_INLINE int32_t mulsh(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * (int64_t)b) >> 32);
}

FAST_INLINE uint32_t mull(int32_t a, int32_t b)
{
    return (uint32_t)a * (uint32_t)b;
}

/*
 * The original's rounding shift,
 *     rshift(v, s) = ((v + 2^(s-1)) >> s) - ((v & (2^(s+1) - 1)) == 2^(s-1)),
 * is round-half-to-even of v / 2^s. Writing v = q * 2^s + r (0 <= r < 2^s)
 * and checking r < 2^(s-1), r > 2^(s-1) and r == 2^(s-1) (q even / odd)
 * shows it equals
 *     (v + 2^(s-1) - 1 + ((v >> s) & 1)) >> s
 * which needs no compare. It is used where v + 2^(s-1) cannot overflow,
 * which is also the condition under which the original is defined.
 */
FAST_INLINE int32_t rshift32(int32_t value, unsigned shift)
{
    return (value + (((int32_t)1 << (shift - 1)) - 1) + ((value >> shift) & 1)) >> shift;
}

/* Rounding shift of a 64-bit value, for the per-subband terms that are left in 64 bits. */
FAST_INLINE int64_t rshift64(int64_t value, unsigned shift)
{
    const int64_t rounding = (int64_t)1 << (shift - 1);
    const int64_t mask = ((int64_t)1 << (shift + 1)) - 1;
    return ((value + rounding) >> shift) - ((value & mask) == rounding);
}

/*
 * Clip into [-2^23, 2^23 - 1]. The original's bit test returns
 * (a >> 31) ^ (2^23 - 1) out of range, i.e. -2^23 below and 2^23 - 1
 * above: plain saturation, which maps to MIN/MAX instructions.
 */
FAST_INLINE int32_t clip24(int32_t a)
{
    const int32_t lo = -((int32_t)1 << 23), hi = ((int32_t)1 << 23) - 1;
    return a < lo ? lo : (a > hi ? hi : a);
}

FAST_INLINE int32_t clip(int32_t a, int32_t amin, int32_t amax)
{
    return a < amin ? amin : (a > amax ? amax : a);
}

FAST_INLINE int32_t diffsign(int32_t x, int32_t y)
{
    return (x > y) - (x < y);
}

/*
 * round_half_even((M * 2^32 + a * b) / 2^32), i.e. the original's
 * rshift64((int64_t)M << 32 + (int64_t)a * b, 32), for |M| < 2^30 and
 * |a * b| < 2^61. With H = mulsh(a, b), L = mull(a, b) the value is
 * (M + H) * 2^32 + L; adding 2^31 carries into the high word exactly when
 * L >= 2^31, and the tie (low 33 bits == 2^31) is L == 2^31 with
 * M + H even. The result is below 2^31 in magnitude.
 */
FAST_INLINE int32_t round_hi_plus(int32_t m, int32_t a, int32_t b)
{
    const int32_t h = m + mulsh(a, b);
    const uint32_t l = mull(a, b);
    const int32_t tie = (l == 0x80000000u) & !(h & 1);
    return h + (int32_t)(l >> 31) - tie;
}

static const int32_t quantize_intervals_LF[65] = {
      -9948,    9948,   29860,   49808,   69822,   89926,  110144,  130502,
     151026,  171738,  192666,  213832,  235264,  256982,  279014,  301384,
     324118,  347244,  370790,  394782,  419250,  444226,  469742,  495832,
     522536,  549890,  577936,  606720,  636290,  666700,  698006,  730270,
     763562,  797958,  833538,  870398,  908640,  948376,  989740, 1032874,
    1077948, 1125150, 1174700, 1226850, 1281900, 1340196, 1402156, 1468282,
    1539182, 1615610, 1698514, 1789098, 1888944, 2000168, 2125700, 2269750,
    2438670, 2642660, 2899462, 3243240, 3746078, 4535138, 5664098, 7102424,
    8897462,
};
static const int32_t invert_quantize_dither_factors_LF[65] = {
       9948,   9948,   9962,   9988,  10026,  10078,  10142,  10218,
      10306,  10408,  10520,  10646,  10784,  10934,  11098,  11274,
      11462,  11664,  11880,  12112,  12358,  12618,  12898,  13194,
      13510,  13844,  14202,  14582,  14988,  15422,  15884,  16380,
      16912,  17484,  18098,  18762,  19480,  20258,  21106,  22030,
      23044,  24158,  25390,  26760,  28290,  30008,  31954,  34172,
      36728,  39700,  43202,  47382,  52462,  58762,  66770,  77280,
      91642, 112348, 144452, 199326, 303512, 485546, 643414, 794914,
    1000124,
};
static const int32_t quantize_dither_factors_LF[65] = {
        0,     4,     7,    10,    13,    16,    19,    22,
       26,    28,    32,    35,    38,    41,    44,    47,
       51,    54,    58,    62,    65,    70,    74,    79,
       84,    90,    95,   102,   109,   116,   124,   133,
      143,   154,   166,   180,   195,   212,   231,   254,
      279,   308,   343,   383,   430,   487,   555,   639,
      743,   876,  1045,  1270,  1575,  2002,  2628,  3591,
     5177,  8026, 13719, 26047, 45509, 39467, 37875, 51303,
        0,
};
static const int16_t quantize_factor_select_offset_LF[65] = {
      0, -21, -19, -17, -15, -12, -10,  -8,
     -6,  -4,  -1,   1,   3,   6,   8,  10,
     13,  15,  18,  20,  23,  26,  29,  31,
     34,  37,  40,  43,  47,  50,  53,  57,
     60,  64,  68,  72,  76,  80,  85,  89,
     94,  99, 105, 110, 116, 123, 129, 136,
    144, 152, 161, 171, 182, 194, 207, 223,
    241, 263, 291, 328, 382, 467, 522, 522,
    522,
};


static const int32_t quantize_intervals_MLF[9] = {
    -89806, 89806, 278502, 494338, 759442, 1113112, 1652322, 2720256, 5190186,
};
static const int32_t invert_quantize_dither_factors_MLF[9] = {
    89806, 89806, 98890, 116946, 148158, 205512, 333698, 734236, 1735696,
};
static const int32_t quantize_dither_factors_MLF[9] = {
    0, 2271, 4514, 7803, 14339, 32047, 100135, 250365, 0,
};
static const int16_t quantize_factor_select_offset_MLF[9] = {
    0, -14, 6, 29, 58, 96, 154, 270, 521,
};


static const int32_t quantize_intervals_MHF[3] = {
    -194080, 194080, 890562,
};
static const int32_t invert_quantize_dither_factors_MHF[3] = {
    194080, 194080, 502402,
};
static const int32_t quantize_dither_factors_MHF[3] = {
    0, 77081, 0,
};
static const int16_t quantize_factor_select_offset_MHF[3] = {
    0, -33, 136,
};


static const int32_t quantize_intervals_HF[5] = {
    -163006, 163006, 542708, 1120554, 2669238,
};
static const int32_t invert_quantize_dither_factors_HF[5] = {
    163006, 163006, 216698, 361148, 1187538,
};
static const int32_t quantize_dither_factors_HF[5] = {
    0, 13423, 36113, 206598, 0,
};
static const int16_t quantize_factor_select_offset_HF[5] = {
    0, -8, 33, 95, 262,
};


static const int32_t hd_quantize_intervals_LF[257] = {
      -2436,    2436,    7308,   12180,   17054,   21930,   26806,   31686,
      36566,   41450,   46338,   51230,   56124,   61024,   65928,   70836,
      75750,   80670,   85598,   90530,   95470,  100418,  105372,  110336,
     115308,  120288,  125278,  130276,  135286,  140304,  145334,  150374,
     155426,  160490,  165566,  170654,  175756,  180870,  185998,  191138,
     196294,  201466,  206650,  211850,  217068,  222300,  227548,  232814,
     238096,  243396,  248714,  254050,  259406,  264778,  270172,  275584,
     281018,  286470,  291944,  297440,  302956,  308496,  314056,  319640,
     325248,  330878,  336532,  342212,  347916,  353644,  359398,  365178,
     370986,  376820,  382680,  388568,  394486,  400430,  406404,  412408,
     418442,  424506,  430600,  436726,  442884,  449074,  455298,  461554,
     467844,  474168,  480528,  486922,  493354,  499820,  506324,  512866,
     519446,  526064,  532722,  539420,  546160,  552940,  559760,  566624,
     573532,  580482,  587478,  594520,  601606,  608740,  615920,  623148,
     630426,  637754,  645132,  652560,  660042,  667576,  675164,  682808,
     690506,  698262,  706074,  713946,  721876,  729868,  737920,  746036,
     754216,  762460,  770770,  779148,  787594,  796108,  804694,  813354,
     822086,  830892,  839774,  848736,  857776,  866896,  876100,  885386,
     894758,  904218,  913766,  923406,  933138,  942964,  952886,  962908,
     973030,  983254,  993582, 1004020, 1014566, 1025224, 1035996, 1046886,
    1057894, 1069026, 1080284, 1091670, 1103186, 1114838, 1126628, 1138558,
    1150634, 1162858, 1175236, 1187768, 1200462, 1213320, 1226346, 1239548,
    1252928, 1266490, 1280242, 1294188, 1308334, 1322688, 1337252, 1352034,
    1367044, 1382284, 1397766, 1413494, 1429478, 1445728, 1462252, 1479058,
    1496158, 1513562, 1531280, 1549326, 1567710, 1586446, 1605550, 1625034,
    1644914, 1665208, 1685932, 1707108, 1728754, 1750890, 1773542, 1796732,
    1820488, 1844840, 1869816, 1895452, 1921780, 1948842, 1976680, 2005338,
    2034868, 2065322, 2096766, 2129260, 2162880, 2197708, 2233832, 2271352,
    2310384, 2351050, 2393498, 2437886, 2484404, 2533262, 2584710, 2639036,
    2696578, 2757738, 2822998, 2892940, 2968278, 3049896, 3138912, 3236760,
    3345312, 3467068, 3605434, 3765154, 3952904, 4177962, 4452178, 4787134,
    5187290, 5647128, 6159120, 6720518, 7332904, 8000032, 8726664, 9518152,
    10380372,
};
static const int32_t hd_invert_quantize_dither_factors_LF[257] = {
      2436,   2436,   2436,   2436,   2438,   2438,   2438,   2440,
      2442,   2442,   2444,   2446,   2448,   2450,   2454,   2456,
      2458,   2462,   2464,   2468,   2472,   2476,   2480,   2484,
      2488,   2492,   2498,   2502,   2506,   2512,   2518,   2524,
      2528,   2534,   2540,   2548,   2554,   2560,   2568,   2574,
      2582,   2588,   2596,   2604,   2612,   2620,   2628,   2636,
      2646,   2654,   2664,   2672,   2682,   2692,   2702,   2712,
      2722,   2732,   2742,   2752,   2764,   2774,   2786,   2798,
      2810,   2822,   2834,   2846,   2858,   2870,   2884,   2896,
      2910,   2924,   2938,   2952,   2966,   2980,   2994,   3010,
      3024,   3040,   3056,   3070,   3086,   3104,   3120,   3136,
      3154,   3170,   3188,   3206,   3224,   3242,   3262,   3280,
      3300,   3320,   3338,   3360,   3380,   3400,   3422,   3442,
      3464,   3486,   3508,   3532,   3554,   3578,   3602,   3626,
      3652,   3676,   3702,   3728,   3754,   3780,   3808,   3836,
      3864,   3892,   3920,   3950,   3980,   4010,   4042,   4074,
      4106,   4138,   4172,   4206,   4240,   4276,   4312,   4348,
      4384,   4422,   4460,   4500,   4540,   4580,   4622,   4664,
      4708,   4752,   4796,   4842,   4890,   4938,   4986,   5036,
      5086,   5138,   5192,   5246,   5300,   5358,   5416,   5474,
      5534,   5596,   5660,   5726,   5792,   5860,   5930,   6002,
      6074,   6150,   6226,   6306,   6388,   6470,   6556,   6644,
      6736,   6828,   6924,   7022,   7124,   7228,   7336,   7448,
      7562,   7680,   7802,   7928,   8058,   8192,   8332,   8476,
      8624,   8780,   8940,   9106,   9278,   9458,   9644,   9840,
     10042,  10252,  10472,  10702,  10942,  11194,  11458,  11734,
     12024,  12328,  12648,  12986,  13342,  13720,  14118,  14540,
     14990,  15466,  15976,  16520,  17102,  17726,  18398,  19124,
     19908,  20760,  21688,  22702,  23816,  25044,  26404,  27922,
     29622,  31540,  33720,  36222,  39116,  42502,  46514,  51334,
     57218,  64536,  73830,  85890, 101860, 123198, 151020, 183936,
    216220, 243618, 268374, 293022, 319362, 347768, 378864, 412626, 449596,
};
static const int32_t hd_quantize_dither_factors_LF[256] = {
       0,    0,    0,    1,    0,    0,    1,    1,
       0,    1,    1,    1,    1,    1,    1,    1,
       1,    1,    1,    1,    1,    1,    1,    1,
       1,    2,    1,    1,    2,    2,    2,    1,
       2,    2,    2,    2,    2,    2,    2,    2,
       2,    2,    2,    2,    2,    2,    2,    3,
       2,    3,    2,    3,    3,    3,    3,    3,
       3,    3,    3,    3,    3,    3,    3,    3,
       3,    3,    3,    3,    3,    4,    3,    4,
       4,    4,    4,    4,    4,    4,    4,    4,
       4,    4,    4,    4,    5,    4,    4,    5,
       4,    5,    5,    5,    5,    5,    5,    5,
       5,    5,    6,    5,    5,    6,    5,    6,
       6,    6,    6,    6,    6,    6,    6,    7,
       6,    7,    7,    7,    7,    7,    7,    7,
       7,    7,    8,    8,    8,    8,    8,    8,
       8,    9,    9,    9,    9,    9,    9,    9,
      10,   10,   10,   10,   10,   11,   11,   11,
      11,   11,   12,   12,   12,   12,   13,   13,
      13,   14,   14,   14,   15,   15,   15,   15,
      16,   16,   17,   17,   17,   18,   18,   18,
      19,   19,   20,   21,   21,   22,   22,   23,
      23,   24,   25,   26,   26,   27,   28,   29,
      30,   31,   32,   33,   34,   35,   36,   37,
      39,   40,   42,   43,   45,   47,   49,   51,
      53,   55,   58,   60,   63,   66,   69,   73,
      76,   80,   85,   89,   95,  100,  106,  113,
     119,  128,  136,  146,  156,  168,  182,  196,
     213,  232,  254,  279,  307,  340,  380,  425,
     480,  545,  626,  724,  847, 1003, 1205, 1471,
    1830, 2324, 3015, 3993, 5335, 6956, 8229, 8071,
    6850, 6189, 6162, 6585, 7102, 7774, 8441, 9243,
};
static const int16_t hd_quantize_factor_select_offset_LF[257] = {
      0, -22, -21, -21, -20, -20, -19, -19,
    -18, -18, -17, -17, -16, -16, -15, -14,
    -14, -13, -13, -12, -12, -11, -11, -10,
    -10,  -9,  -9,  -8,  -7,  -7,  -6,  -6,
     -5,  -5,  -4,  -4,  -3,  -3,  -2,  -1,
     -1,   0,   0,   1,   1,   2,   2,   3,
      4,   4,   5,   5,   6,   6,   7,   8,
      8,   9,   9,  10,  11,  11,  12,  12,
     13,  14,  14,  15,  15,  16,  17,  17,
     18,  19,  19,  20,  20,  21,  22,  22,
     23,  24,  24,  25,  26,  26,  27,  28,
     28,  29,  30,  30,  31,  32,  33,  33,
     34,  35,  35,  36,  37,  38,  38,  39,
     40,  41,  41,  42,  43,  44,  44,  45,
     46,  47,  48,  48,  49,  50,  51,  52,
     52,  53,  54,  55,  56,  57,  58,  58,
     59,  60,  61,  62,  63,  64,  65,  66,
     67,  68,  69,  69,  70,  71,  72,  73,
     74,  75,  77,  78,  79,  80,  81,  82,
     83,  84,  85,  86,  87,  89,  90,  91,
     92,  93,  94,  96,  97,  98,  99, 101,
    102, 103, 105, 106, 107, 109, 110, 112,
    113, 115, 116, 118, 119, 121, 122, 124,
    125, 127, 129, 130, 132, 134, 136, 137,
    139, 141, 143, 145, 147, 149, 151, 153,
    155, 158, 160, 162, 164, 167, 169, 172,
    174, 177, 180, 182, 185, 188, 191, 194,
    197, 201, 204, 208, 211, 215, 219, 223,
    227, 232, 236, 241, 246, 251, 257, 263,
    269, 275, 283, 290, 298, 307, 317, 327,
    339, 352, 367, 384, 404, 429, 458, 494,
    522, 522, 522, 522, 522, 522, 522, 522, 522,
};


static const int32_t hd_quantize_intervals_MLF[33] = {
      -21236,   21236,   63830,  106798,  150386,  194832,  240376,  287258,
      335726,  386034,  438460,  493308,  550924,  611696,  676082,  744626,
      817986,  896968,  982580, 1076118, 1179278, 1294344, 1424504, 1574386,
     1751090, 1966260, 2240868, 2617662, 3196432, 4176450, 5658260, 7671068,
    10380372,
};
static const int32_t hd_invert_quantize_dither_factors_MLF[33] = {
    21236,  21236,  21360,  21608,  21978,  22468,  23076,   23806,
    24660,  25648,  26778,  28070,  29544,  31228,  33158,   35386,
    37974,  41008,  44606,  48934,  54226,  60840,  69320,   80564,
    96140, 119032, 155576, 221218, 357552, 622468, 859344, 1153464, 1555840,
};
static const int32_t hd_quantize_dither_factors_MLF[32] = {
       0,   31,    62,    93,   123,   152,   183,    214,
     247,  283,   323,   369,   421,   483,   557,    647,
     759,  900,  1082,  1323,  1654,  2120,  2811,   3894,
    5723, 9136, 16411, 34084, 66229, 59219, 73530, 100594,
};
static const int16_t hd_quantize_factor_select_offset_MLF[33] = {
      0, -21, -16, -12,  -7,  -2,   3,   8,
     13,  19,  24,  30,  36,  43,  50,  57,
     65,  74,  83,  93, 104, 117, 131, 147,
    166, 189, 219, 259, 322, 427, 521, 521, 521,
};


static const int32_t hd_quantize_intervals_MHF[9] = {
    -95044, 95044, 295844, 528780, 821332, 1226438, 1890540, 3344850, 6450664,
};
static const int32_t hd_invert_quantize_dither_factors_MHF[9] = {
    95044, 95044, 105754, 127180, 165372, 39736, 424366, 1029946, 2075866,
};
static const int32_t hd_quantize_dither_factors_MHF[8] = {
    0, 2678, 5357, 9548, -31409, 96158, 151395, 261480,
};
static const int16_t hd_quantize_factor_select_offset_MHF[9] = {
    0, -17, 5, 30, 62, 105, 177, 334, 518,
};


static const int32_t hd_quantize_intervals_HF[17] = {
     -45754,   45754,  138496,  234896,  337336,  448310,  570738,  708380,
     866534, 1053262, 1281958, 1577438, 1993050, 2665984, 3900982, 5902844,
    8897462,
};
static const int32_t hd_invert_quantize_dither_factors_HF[17] = {
    45754,  45754,  46988,  49412,  53026,  57950,  64478,   73164,
    84988, 101740, 126958, 168522, 247092, 425842, 809154, 1192708, 1801910,
};
static const int32_t hd_quantize_dither_factors_HF[16] = {
       0,  309,   606,   904,  1231,  1632,  2172,   2956,
    4188, 6305, 10391, 19643, 44688, 95828, 95889, 152301,
};
static const int16_t hd_quantize_factor_select_offset_HF[17] = {
     0, -18,  -8,   2,  13,  25,  38,  53,
    70,  90, 115, 147, 192, 264, 398, 521, 521,
};

struct aptx_tables {
    const int32_t *quantize_intervals;
    const int32_t *invert_quantize_dither_factors;
    const int32_t *quantize_dither_factors;
    const int16_t *quantize_factor_select_offset;
    int tables_size;
    int32_t factor_max;
    int prediction_order;
};

static const struct aptx_tables all_tables[2][NB_SUBBANDS] = {
    {
        {
            /* Low Frequency (0-5.5 kHz) */
            quantize_intervals_LF,
            invert_quantize_dither_factors_LF,
            quantize_dither_factors_LF,
            quantize_factor_select_offset_LF,
            ARRAY_SIZE(quantize_intervals_LF),
            0x11FF,
            24
        },
        {
            /* Medium-Low Frequency (5.5-11kHz) */
            quantize_intervals_MLF,
            invert_quantize_dither_factors_MLF,
            quantize_dither_factors_MLF,
            quantize_factor_select_offset_MLF,
            ARRAY_SIZE(quantize_intervals_MLF),
            0x14FF,
            12
        },
        {
            /* Medium-High Frequency (11-16.5kHz) */
            quantize_intervals_MHF,
            invert_quantize_dither_factors_MHF,
            quantize_dither_factors_MHF,
            quantize_factor_select_offset_MHF,
            ARRAY_SIZE(quantize_intervals_MHF),
            0x16FF,
            6
        },
        {
            /* High Frequency (16.5-22kHz) */
            quantize_intervals_HF,
            invert_quantize_dither_factors_HF,
            quantize_dither_factors_HF,
            quantize_factor_select_offset_HF,
            ARRAY_SIZE(quantize_intervals_HF),
            0x15FF,
            12
        },
    },
    {
        {
            /* Low Frequency (0-5.5 kHz) */
            hd_quantize_intervals_LF,
            hd_invert_quantize_dither_factors_LF,
            hd_quantize_dither_factors_LF,
            hd_quantize_factor_select_offset_LF,
            ARRAY_SIZE(hd_quantize_intervals_LF),
            0x11FF,
            24
        },
        {
            /* Medium-Low Frequency (5.5-11kHz) */
            hd_quantize_intervals_MLF,
            hd_invert_quantize_dither_factors_MLF,
            hd_quantize_dither_factors_MLF,
            hd_quantize_factor_select_offset_MLF,
            ARRAY_SIZE(hd_quantize_intervals_MLF),
            0x14FF,
            12
        },
        {
            /* Medium-High Frequency (11-16.5kHz) */
            hd_quantize_intervals_MHF,
            hd_invert_quantize_dither_factors_MHF,
            hd_quantize_dither_factors_MHF,
            hd_quantize_factor_select_offset_MHF,
            ARRAY_SIZE(hd_quantize_intervals_MHF),
            0x16FF,
            6
        },
        {
            /* High Frequency (16.5-22kHz) */
            hd_quantize_intervals_HF,
            hd_invert_quantize_dither_factors_HF,
            hd_quantize_dither_factors_HF,
            hd_quantize_factor_select_offset_HF,
            ARRAY_SIZE(hd_quantize_intervals_HF),
            0x15FF,
            12
        },
    }
};

static const int16_t quantization_factors[32] = {
    2048, 2093, 2139, 2186, 2233, 2282, 2332, 2383,
    2435, 2489, 2543, 2599, 2656, 2714, 2774, 2834,
    2896, 2960, 3025, 3091, 3158, 3228, 3298, 3371,
    3444, 3520, 3597, 3676, 3756, 3838, 3922, 4008,
};

/*
 * QMF coefficients of the first filter of each pair (outer, inner), as in
 * the original, each followed by the same value times 2^8 for the
 * multiply-high half of the tap (|c| < 2^22, so c * 2^8 < 2^30). The
 * second filter of each pair is the mirror image; see qmf_convolution_pair.
 */
#define QMF_OUTER0(X) X(730), X(-413), X(-9611), X(43626), X(-121026), X(269973), X(-585547), X(2801966), \
                      X(697128), X(-160481), X(27611), X(8478), X(-10043), X(3511), X(688), X(-897)
#define QMF_INNER0(X) X(1033), X(-584), X(-13592), X(61697), X(-171156), X(381799), X(-828088), X(3962579), \
                      X(985888), X(-226954), X(39048), X(11990), X(-14203), X(4966), X(973), X(-1268)
#define COEF_PAIR(c) (c), ((c) * 256)

enum { QMF_OUTER = 0, QMF_INNER = 1 };
static const int32_t qmf_coeffs[2][2 * FILTER_TAPS] = {
    { QMF_OUTER0(COEF_PAIR) },
    { QMF_INNER0(COEF_PAIR) },
};

/* ---- state ---------------------------------------------------------------- */

/* Circular signal buffer, stored twice so a window is always contiguous (as in the original). */
struct qmf_line {
    int32_t buffer[2 * FILTER_TAPS];
    uint32_t pos;
};

struct quantize_state {
    int32_t quantized_sample;
    int32_t quantized_sample_parity_change;
    int32_t error;
};

struct invert_quantize_state {
    int32_t quantization_factor;
    int32_t factor_select;
    int32_t reconstructed_difference;
};

struct prediction_state {
    int32_t prev_sign[2];
    int32_t s_weight[2];
    int32_t d_weight[24];
    int32_t pos;
    int32_t reconstructed_differences[48];
    int32_t previous_reconstructed_sample;
    int32_t predicted_difference;
    int32_t predicted_sample;
};

struct channel_state {
    int32_t codeword_history;
    int32_t dither_parity;
    int32_t dither[NB_SUBBANDS];
    struct qmf_line outer[2];
    struct qmf_line inner[2][2];
    struct quantize_state quantize[NB_SUBBANDS];
    struct invert_quantize_state invert_quantize[NB_SUBBANDS];
    struct prediction_state prediction[NB_SUBBANDS];
};

struct aptx_context {
    struct channel_state channels[NB_CHANNELS];
    uint8_t hd;
    uint8_t sync_idx;
    uint8_t encode_remaining;
};

/* ---- QMF analysis ------------------------------------------------------------ */

FAST_INLINE void qmf_push(struct qmf_line *s, int32_t sample)
{
    s->buffer[s->pos] = sample;
    s->buffer[s->pos + FILTER_TAPS] = sample;
    s->pos = (s->pos + 1) & (FILTER_TAPS - 1);
}

/*
 * QMF convolution. Original: e = sum sig[i] * c[i] in 64 bits, then
 * rshift64_clip24(e, 23).
 *
 * Bounds: every sample is a 24-bit value, |sig[i]| <= 2^23 (input samples
 * are sign-extended 24-bit; inner filter inputs come out of clip24). The
 * coefficients satisfy |c| < 2^22, so c * 2^8 fits. With k = 8 the scheme
 * above gives e = H * 2^24 + P, P in [0, 16 * 2^24) = [0, 2^28).
 *
 * Rounding: bits 0..23 of e are those of P and H * 2^24 shifts to exactly
 * 2 * H, so rshift(e, 23) = 2 * H + rshift(P, 23), with P + 2^22 < 2^32.
 *
 * Clipping is never active: |e| <= 2^23 * sum |c|, and sum |c| is 4741729
 * (outer) and 6705818 (inner), so |rshift(e, 23)| <= 6705818 < 2^23 - 1.
 * The clip is therefore omitted.
 *
 * qmf_round turns the two sums into the rounded output.
 */
FAST_INLINE int32_t qmf_round(uint32_t lo, int32_t hi)
{
    const uint32_t p = lo - ((uint32_t)hi << 24);
    return 2 * hi + (int32_t)((p + ((uint32_t)1 << 22) - 1 + ((p >> 23) & 1)) >> 23);
}

/*
 * Both convolutions of a polyphase pair. The second filter's coefficient k
 * is the first filter's coefficient 15 - k (the original's tables are
 * mirror images), so
 *     b = sum_k sig1[k] * c1[k] = sum_j sig1[15 - j] * c0[j]
 * and each coefficient load serves one tap of each filter. Kept out of
 * line so its registers are allocated on their own.
 */
NO_INLINE void qmf_convolution_pair(const int32_t *sig0, const int32_t *sig1,
                                    const int32_t *coeffs, int32_t out[2])
{
    uint32_t lo0 = 0, lo1 = 0;
    int32_t hi0 = 0, hi1 = 0;
    unsigned j;

    UNROLL_ALL
    for (j = 0; j < FILTER_TAPS; j++) {
        const int32_t c = coeffs[2 * j], c256 = coeffs[2 * j + 1];
        const int32_t x0 = sig0[j], x1 = sig1[FILTER_TAPS - 1 - j];
        lo0 += mull(x0, c);
        hi0 += mulsh(x0, c256);
        lo1 += mull(x1, c);
        hi1 += mulsh(x1, c256);
    }

    out[0] = qmf_round(lo0, hi0);
    out[1] = qmf_round(lo1, hi1);
}

FAST_INLINE void qmf_polyphase_analysis(struct qmf_line signal[2], int bank,
                                        int32_t sample0, int32_t sample1,
                                        int32_t *low_subband_output,
                                        int32_t *high_subband_output)
{
    int32_t a, b, ab[2];

    qmf_push(&signal[0], sample1);
    qmf_push(&signal[1], sample0);
    qmf_convolution_pair(&signal[0].buffer[signal[0].pos], &signal[1].buffer[signal[1].pos],
                         qmf_coeffs[bank], ab);
    a = ab[0];
    b = ab[1];

    /* |a|, |b| < 2^23, so the sum and difference do not overflow. */
    *low_subband_output  = clip24(a + b);
    *high_subband_output = clip24(a - b);
}

FAST_INLINE void qmf_tree_analysis(struct channel_state *channel,
                                   const int32_t samples[4],
                                   int32_t subband_samples[NB_SUBBANDS])
{
    int32_t intermediate[4];

    qmf_polyphase_analysis(channel->outer, QMF_OUTER,
                           samples[0], samples[1], &intermediate[0], &intermediate[2]);
    qmf_polyphase_analysis(channel->outer, QMF_OUTER,
                           samples[2], samples[3], &intermediate[1], &intermediate[3]);

    qmf_polyphase_analysis(channel->inner[0], QMF_INNER,
                           intermediate[0], intermediate[1], &subband_samples[0], &subband_samples[1]);
    qmf_polyphase_analysis(channel->inner[1], QMF_INNER,
                           intermediate[2], intermediate[3], &subband_samples[2], &subband_samples[3]);
}

/* ---- dither -------------------------------------------------------------------- */

FAST_INLINE void generate_dither(struct channel_state *channel)
{
    const int32_t cw = ((channel->quantize[0].quantized_sample & 3) << 0) +
                       ((channel->quantize[1].quantized_sample & 2) << 1) +
                       ((channel->quantize[2].quantized_sample & 1) << 3);
    int64_t m;
    int32_t d;
    unsigned subband;

    channel->codeword_history = (cw << 8) + (int32_t)((uint32_t)channel->codeword_history << 4);

    /* Once per channel and codeword; left as in the original. */
    m = (int64_t)5184443 * (channel->codeword_history >> 7);
    d = (int32_t)((m * 4) + (m >> 22));
    for (subband = 0; subband < NB_SUBBANDS; subband++)
        channel->dither[subband] = (int32_t)((uint32_t)d << (23 - 5 * subband));
    channel->dither_parity = (d >> 25) & 1;
}

/* ---- quantisation ------------------------------------------------------------------ */

/*
 * Original: count steps of the binary search where
 *     (int64_t)factor * intervals[idx + i] <= (int64_t)value << 24.
 * For an integer v, p <= v * 2^24  <=>  ceil(p / 2^24) <= v
 *                                  <=>  v + floor(-p / 2^24) >= 0.
 * floor(-p / 2^24) = mulsh(factor * 2^8, -intervals[idx + i]): factor is at
 * most 4008 * 2^11 < 2^23 (quantization_factors[] << 11, shifted right), so
 * factor * 2^8 < 2^31; |intervals| < 2^24, so the negation fits.
 */
FAST_INLINE int32_t bin_search(int32_t value, int32_t factor256,
                               const int32_t *intervals, int nb_intervals)
{
    int32_t idx = 0;
    int i;

    UNROLL_ALL
    for (i = nb_intervals >> 1; i > 0; i >>= 1)
        if (value + mulsh(factor256, -intervals[idx + i]) >= 0)
            idx += i;

    return idx;
}

/*
 * Original: rshift64((int64_t)d * qdf, 23), for d in [-2^23, -1] and
 * |qdf| < 2^19 (true of all quantize_dither_factors tables). d * 2^8
 * (>= -2^31) and qdf * 2 fit, so h = mulsh(d * 2^8, qdf * 2) is
 * floor(d * qdf / 2^23). Bit 23 of the product is h & 1 and its low 23 bits
 * are those of mull(d, qdf); the rounding identity at rshift32 applied to
 * (h, low bits) gives h + ((low + 2^22 - 1 + (h & 1)) >> 23).
 */
FAST_INLINE int32_t mul_round23(int32_t d, int32_t qdf)
{
    const int32_t h = mulsh(d * 256, qdf * 2);
    const uint32_t low = mull(d, qdf) & (((uint32_t)1 << 23) - 1);
    return h + (int32_t)((low + ((uint32_t)1 << 22) - 1 + (uint32_t)(h & 1)) >> 23);
}

FAST_INLINE void quantize_difference(struct quantize_state *quantize,
                                     int32_t sample_difference,
                                     int32_t dither,
                                     int32_t quantization_factor,
                                     const struct aptx_tables *tables)
{
    const int32_t *intervals = tables->quantize_intervals;
    int32_t quantized_sample, dithered_sample, parity_change;
    int32_t d, mean, interval, inv, sample_difference_abs, qdf;
    int64_t error;

    sample_difference_abs = sample_difference;
    if (sample_difference_abs < 0)
        sample_difference_abs = -sample_difference_abs;
    if (sample_difference_abs > ((int32_t)1 << 23) - 1)
        sample_difference_abs = ((int32_t)1 << 23) - 1;

    quantized_sample = bin_search(sample_difference_abs >> 4,
                                  quantization_factor * 256,
                                  intervals, tables->tables_size);

    /*
     * mulsh(dither, dither) is in [0, 2^30], so the rounding shift cannot
     * overflow; d ends up in [-2^23, -1].
     */
    d = clip24(rshift32(mulsh(dither, dither), 7)) - ((int32_t)1 << 23);

    qdf = tables->quantize_dither_factors[quantized_sample];
    d = mul_round23(d, qdf);

    intervals += quantized_sample;
    mean = (intervals[1] + intervals[0]) / 2;
    interval = (intervals[1] - intervals[0]) * (-(sample_difference < 0) | 1);

    /*
     * Original: rshift64_clip24(dither * interval + (clip24(mean + d) << 32), 32).
     * |dither| <= 2^31, |interval| < 2^22, |clip24(..)| <= 2^23: see round_hi_plus.
     */
    dithered_sample = clip24(round_hi_plus(clip24(mean + d), dither, interval));

    /* Once per subband; left in 64 bits as in the original. */
    error = ((int64_t)sample_difference_abs << 20) - (int64_t)dithered_sample * (int64_t)quantization_factor;
    quantize->error = (int32_t)rshift64(error, 23);
    if (quantize->error < 0)
        quantize->error = -quantize->error;

    parity_change = quantized_sample;
    if (error < 0)
        quantized_sample--;
    else
        parity_change--;

    inv = -(sample_difference < 0);
    quantize->quantized_sample               = quantized_sample ^ inv;
    quantize->quantized_sample_parity_change = parity_change    ^ inv;
}

FAST_INLINE void encode_channel(struct channel_state *channel, const int32_t samples[4], int hd)
{
    int32_t subband_samples[NB_SUBBANDS];
    unsigned subband;
    PROFILE_START();

    qmf_tree_analysis(channel, samples, subband_samples);
    PROFILE_MARK(APTX_FAST_PROFILE_QMF);
    generate_dither(channel);

    UNROLL_ALL
    for (subband = 0; subband < NB_SUBBANDS; subband++) {
        const int32_t diff = clip24(subband_samples[subband] - channel->prediction[subband].predicted_sample);
        quantize_difference(&channel->quantize[subband], diff,
                            channel->dither[subband],
                            channel->invert_quantize[subband].quantization_factor,
                            &all_tables[hd][subband]);
    }
    PROFILE_MARK(APTX_FAST_PROFILE_QUANTIZE);
}

/* ---- inverse quantisation and prediction ------------------------------------------ */

FAST_INLINE void invert_quantization(struct invert_quantize_state *invert_quantize,
                                     int32_t quantized_sample, int32_t dither,
                                     const struct aptx_tables *tables)
{
    int32_t qr, idx, shift, factor_select;

    idx = (quantized_sample ^ -(quantized_sample < 0)) + 1;
    qr = tables->quantize_intervals[idx] / 2;
    if (quantized_sample < 0)
        qr = -qr;

    /* Original: rshift64_clip24((qr << 32) + dither * idf, 32); |idf| < 2^22, |qr| < 2^23. */
    qr = clip24(round_hi_plus(qr, dither, tables->invert_quantize_dither_factors[idx]));

    /*
     * Original: (int32_t)(((int64_t)factor * qr) >> 19). factor < 2^23 (see
     * bin_search) so factor * 2^8 < 2^31; qr is clipped to 24 bits so
     * qr * 2^5 fits; mulsh of the two is floor(factor * qr * 2^13 / 2^32),
     * the same value. Its magnitude is below 2^27.
     */
    invert_quantize->reconstructed_difference = mulsh(invert_quantize->quantization_factor * 256, qr * 32);

    /* update factor_select */
    factor_select = 32620 * invert_quantize->factor_select;
    factor_select = rshift32(factor_select + (tables->quantize_factor_select_offset[idx] * (1 << 15)), 15);
    invert_quantize->factor_select = clip(factor_select, 0, tables->factor_max);

    /* update quantization factor */
    idx = (invert_quantize->factor_select & 0xFF) >> 3;
    shift = (tables->factor_max - invert_quantize->factor_select) >> 8;
    invert_quantize->quantization_factor = (quantization_factors[idx] << 11) >> shift;
}

/*
 * Bounds used by prediction_filtering, all invariants of the state:
 *
 * - |reconstructed_difference| < 2^27: factor <= 4008 * 2^11 and
 *   |qr| <= 2^23, so |factor * qr| / 2^19 <= 131334144 < 2^27.
 * - |d_weight| < 2^23. The update is w' = w - rshift(w - t, 8) with
 *   t in {-2^23, 0, 2^23}; w' lies between w and t and equals t only if
 *   w == t, and weights start at 0, so they never reach +-2^23 (checked
 *   exhaustively over all |w| < 2^23).
 * - Because t is a multiple of 2^9, bit 8 and the low 8 bits of w - t are
 *   those of w, so rshift(w - t, 8) = rshift(w, 8) - t / 2^8 and
 *   w' = w - rshift(w, 8) + srd * diffsign(rd, 0) * 2^15.
 */
FAST_INLINE void prediction_filtering(struct prediction_state *prediction,
                                      int32_t reconstructed_difference,
                                      int order)
{
    int32_t reconstructed_sample, predictor, c, r;
    int32_t *rd1, *rd2;
    const int32_t *window;
    uint32_t lo;
    int32_t hi;
    int i, p;

    reconstructed_sample = clip24(reconstructed_difference + prediction->predicted_sample);

    /*
     * Original: clip24((int32_t)((sw0 * prev + sw1 * rs) >> 22)) in 64 bits.
     * |s_weight[0]| <= 0x300000 and |s_weight[1]| <= 0x3C0000 + 0x300000
     * (the clip ranges in process_subband), so s_weight * 2^8 < 2^31; two
     * terms with k = 8 give e = H * 2^24 + P, P < 2^25, and
     * e >> 22 = 4 * H + (P >> 22). |e| < 2^47, so this is below 2^25 and
     * the original's cast does not wrap.
     */
    {
        const int32_t sw0 = prediction->s_weight[0], sw1 = prediction->s_weight[1];
        const int32_t prev = prediction->previous_reconstructed_sample;
        const int32_t h = mulsh(sw0 * 256, prev) + mulsh(sw1 * 256, reconstructed_sample);
        const uint32_t l = mull(sw0, prev) + mull(sw1, reconstructed_sample);
        const uint32_t pl = l - ((uint32_t)h << 24);
        predictor = clip24(h * 4 + (int32_t)(pl >> 22));
    }
    prediction->previous_reconstructed_sample = reconstructed_sample;

    /* History update exactly as the original (two copies, order apart). */
    rd1 = prediction->reconstructed_differences;
    rd2 = rd1 + order;
    p = prediction->pos;
    rd1[p] = rd2[p];
    p = (p + 1 == order) ? 0 : p + 1;
    prediction->pos = p;
    rd2[p] = reconstructed_difference;
    /*
     * The original reads rdiff[-order .. 0] with rdiff = &rd2[p]; window
     * points at rdiff[-order] (that is rd1[p]) so all offsets are
     * non-negative, which load instructions encode directly.
     */
    window = &rd1[p];

    /*
     * Original loop, per tap i:
     *     srd = sign of rdiff[-i-1];         (window[order - i - 1])
     *     d_weight[i] -= rshift32(d_weight[i] - srd * srd0, 8);
     *     sum += (int64_t)rdiff[-i] * d_weight[i];   (window[order - i])
     * Weight update rewritten as above (c = +-2^15 or 0). The sum has at
     * most 24 terms with |w| < 2^23, so w * 2^8 fits and k = 8 gives
     * sum = H * 2^24 + P, P < 24 * 2^24 < 2^32. |sum| < 24 * 2^27 * 2^23
     * < 2^55, so |H| < 2^31. The original takes (int32_t)(sum >> 22), i.e.
     * sum >> 22 modulo 2^32, which is 4 * H + (P >> 22) computed modulo
     * 2^32.
     */
    c = diffsign(reconstructed_difference, 0) * ((int32_t)1 << 15);
    lo = 0;
    hi = 0;
    r = window[order];
    UNROLL_ALL
    for (i = 0; i < order; i++) {
        const int32_t rn = window[order - i - 1];
        int32_t w = prediction->d_weight[i];
        w = w - ((w + 127 + ((w >> 8) & 1)) >> 8) + (rn < 0 ? -c : c);
        prediction->d_weight[i] = w;
        lo += mull(r, w);
        hi += mulsh(r, w * 256);
        r = rn;
    }

    {
        const uint32_t pl = lo - ((uint32_t)hi << 24);
        const int32_t sum22 = (int32_t)(((uint32_t)hi << 2) + (pl >> 22));
        prediction->predicted_difference = clip24(sum22);
    }
    prediction->predicted_sample = clip24(predictor + prediction->predicted_difference);
}

FAST_INLINE void process_subband(struct invert_quantize_state *invert_quantize,
                                 struct prediction_state *prediction,
                                 int32_t quantized_sample, int32_t dither,
                                 const struct aptx_tables *tables)
{
    int32_t sign, same_sign[2], weight[2], sw1, range;

    invert_quantization(invert_quantize, quantized_sample, dither, tables);

    sign = diffsign(invert_quantize->reconstructed_difference,
                    -prediction->predicted_difference);
    same_sign[0] = sign * prediction->prev_sign[0];
    same_sign[1] = sign * prediction->prev_sign[1];
    prediction->prev_sign[0] = prediction->prev_sign[1];
    prediction->prev_sign[1] = sign | 1;

    range = 0x100000;
    sw1 = rshift32(-same_sign[1] * prediction->s_weight[1], 1);
    sw1 = (clip(sw1, -range, range) & ~0xF) * 16;

    range = 0x300000;
    weight[0] = 254 * prediction->s_weight[0] + 0x800000 * same_sign[0] + sw1;
    prediction->s_weight[0] = clip(rshift32(weight[0], 8), -range, range);

    range = 0x3C0000 - prediction->s_weight[0];
    weight[1] = 255 * prediction->s_weight[1] + 0xC00000 * same_sign[1];
    prediction->s_weight[1] = clip(rshift32(weight[1], 8), -range, range);

    prediction_filtering(prediction,
                         invert_quantize->reconstructed_difference,
                         tables->prediction_order);
}

/* The prediction order is a per-subband constant; passing it as such lets the tap loop unroll. */
FAST_INLINE void invert_quantize_and_prediction(struct channel_state *channel, int hd)
{
    static const int order[NB_SUBBANDS] = { 24, 12, 6, 12 };
    unsigned subband;

    UNROLL_ALL
    for (subband = 0; subband < NB_SUBBANDS; subband++) {
        struct aptx_tables t = all_tables[hd][subband];
        t.prediction_order = order[subband];
        process_subband(&channel->invert_quantize[subband],
                        &channel->prediction[subband],
                        channel->quantize[subband].quantized_sample,
                        channel->dither[subband],
                        &t);
    }
}

/* ---- sync and packing ------------------------------------------------------------ */

FAST_INLINE int32_t quantized_parity(const struct channel_state *channel)
{
    int32_t parity = channel->dither_parity;
    unsigned subband;

    for (subband = 0; subband < NB_SUBBANDS; subband++)
        parity ^= channel->quantize[subband].quantized_sample;

    return parity & 1;
}

FAST_INLINE int check_parity(const struct channel_state channels[NB_CHANNELS], uint8_t *sync_idx)
{
    const int32_t parity = quantized_parity(&channels[0]) ^ quantized_parity(&channels[1]);
    const int32_t eighth = *sync_idx == 7;

    *sync_idx = (*sync_idx + 1) & 7;
    return parity ^ eighth;
}

FAST_INLINE void insert_sync(struct channel_state channels[NB_CHANNELS], uint8_t *sync_idx)
{
    static const unsigned map[] = { 1, 2, 0, 3 };
    struct quantize_state *min = &channels[NB_CHANNELS - 1].quantize[map[0]];
    struct channel_state *c;
    unsigned i;

    if (check_parity(channels, sync_idx)) {
        for (c = &channels[NB_CHANNELS - 1]; c >= channels; c--)
            for (i = 0; i < NB_SUBBANDS; i++)
                if (c->quantize[map[i]].error < min->error)
                    min = &c->quantize[map[i]];

        min->quantized_sample = min->quantized_sample_parity_change;
    }
}

FAST_INLINE uint16_t pack_codeword(const struct channel_state *channel)
{
    const int32_t parity = quantized_parity(channel);
    return (uint16_t)((((channel->quantize[3].quantized_sample & 0x06) | parity) << 13)
                    | (((channel->quantize[2].quantized_sample & 0x03)         ) << 11)
                    | (((channel->quantize[1].quantized_sample & 0x0F)         ) <<  7)
                    | (((channel->quantize[0].quantized_sample & 0x7F)         ) <<  0));
}

FAST_INLINE uint32_t pack_codeword_hd(const struct channel_state *channel)
{
    const int32_t parity = quantized_parity(channel);
    return (uint32_t)((((channel->quantize[3].quantized_sample & 0x01E) | parity) << 19)
                    | (((channel->quantize[2].quantized_sample & 0x00F)         ) << 15)
                    | (((channel->quantize[1].quantized_sample & 0x03F)         ) <<  9)
                    | (((channel->quantize[0].quantized_sample & 0x1FF)         ) <<  0));
}

/* One codeword: 4 frames per channel, 24-bit sample values in 32-bit integers. */
FAST_INLINE void encode_samples(struct aptx_context *ctx, int32_t samples[NB_CHANNELS][4],
                                uint8_t *output, int hd)
{
    unsigned channel;

    for (channel = 0; channel < NB_CHANNELS; channel++)
        encode_channel(&ctx->channels[channel], samples[channel], hd);

    insert_sync(ctx->channels, &ctx->sync_idx);

    for (channel = 0; channel < NB_CHANNELS; channel++) {
        PROFILE_START();
        invert_quantize_and_prediction(&ctx->channels[channel], hd);
        PROFILE_MARK(APTX_FAST_PROFILE_PREDICTION);
        if (hd) {
            const uint32_t codeword = pack_codeword_hd(&ctx->channels[channel]);
            output[3 * channel + 0] = (uint8_t)((codeword >> 16) & 0xFF);
            output[3 * channel + 1] = (uint8_t)((codeword >>  8) & 0xFF);
            output[3 * channel + 2] = (uint8_t)((codeword >>  0) & 0xFF);
        } else {
            const uint16_t codeword = pack_codeword(&ctx->channels[channel]);
            output[2 * channel + 0] = (uint8_t)((codeword >> 8) & 0xFF);
            output[2 * channel + 1] = (uint8_t)((codeword >> 0) & 0xFF);
        }
    }
}

/* The two specialisations; everything above is inlined into them. */
static void encode_samples_aptx(struct aptx_context *ctx, int32_t samples[NB_CHANNELS][4], uint8_t *output)
{
    encode_samples(ctx, samples, output, 0);
}

static void encode_samples_aptxhd(struct aptx_context *ctx, int32_t samples[NB_CHANNELS][4], uint8_t *output)
{
    encode_samples(ctx, samples, output, 1);
}

static inline void encode_one(struct aptx_context *ctx, int32_t samples[NB_CHANNELS][4], uint8_t *output)
{
    if (ctx->hd)
        encode_samples_aptxhd(ctx, samples, output);
    else
        encode_samples_aptx(ctx, samples, output);
}

/* ---- public API -------------------------------------------------------------------- */

const int aptx_major = FREEAPTX_MAJOR;
const int aptx_minor = FREEAPTX_MINOR;
const int aptx_patch = FREEAPTX_PATCH;

struct aptx_context *aptx_init(int hd)
{
    struct aptx_context *ctx = (struct aptx_context *)malloc(sizeof(*ctx));

    if (!ctx)
        return NULL;
    ctx->hd = hd ? 1 : 0;
    aptx_reset(ctx);
    return ctx;
}

void aptx_reset(struct aptx_context *ctx)
{
    const uint8_t hd = ctx->hd;
    unsigned i, chan, subband;

    for (i = 0; i < sizeof(*ctx); i++)
        ((unsigned char *)ctx)[i] = 0;

    ctx->hd = hd;
    ctx->encode_remaining = (LATENCY_SAMPLES + 3) / 4;

    for (chan = 0; chan < NB_CHANNELS; chan++) {
        for (subband = 0; subband < NB_SUBBANDS; subband++) {
            ctx->channels[chan].prediction[subband].prev_sign[0] = 1;
            ctx->channels[chan].prediction[subband].prev_sign[1] = 1;
        }
    }
}

void aptx_finish(struct aptx_context *ctx)
{
    free(ctx);
}

size_t aptx_encode(struct aptx_context *ctx, const unsigned char *input, size_t input_size,
                   unsigned char *output, size_t output_size, size_t *written)
{
    const size_t sample_size = ctx->hd ? 6 : 4;
    int32_t samples[NB_CHANNELS][4];
    unsigned sample, channel;
    size_t ipos, opos;

    for (ipos = 0, opos = 0; ipos + 3 * NB_CHANNELS * 4 <= input_size && opos + sample_size <= output_size;
         opos += sample_size) {
        for (sample = 0; sample < 4; sample++) {
            for (channel = 0; channel < NB_CHANNELS; channel++, ipos += 3) {
                samples[channel][sample] = (int32_t)(((uint32_t)input[ipos + 0] << 0) |
                                                     ((uint32_t)input[ipos + 1] << 8) |
                                                     ((uint32_t)(int8_t)input[ipos + 2] << 16));
            }
        }
        encode_one(ctx, samples, output + opos);
    }

    *written = opos;
    return ipos;
}

int aptx_encode_finish(struct aptx_context *ctx, unsigned char *output, size_t output_size, size_t *written)
{
    const size_t sample_size = ctx->hd ? 6 : 4;
    int32_t samples[NB_CHANNELS][4] = { { 0 } };
    size_t opos;

    if (ctx->encode_remaining == 0) {
        *written = 0;
        return 1;
    }

    for (opos = 0; ctx->encode_remaining > 0 && opos + sample_size <= output_size;
         ctx->encode_remaining--, opos += sample_size)
        encode_one(ctx, samples, output + opos);

    *written = opos;

    if (ctx->encode_remaining > 0)
        return 0;

    aptx_reset(ctx);
    return 1;
}

/*
 * 16-bit input: the original library sees the 24-bit value s << 8 (16-bit
 * audio zero-padded to 24 bits), so that is what is fed to the filter.
 */
size_t aptx_fast_encode16(struct aptx_context *ctx, const int16_t *pcm, size_t frames,
                          uint8_t *out, size_t out_cap)
{
    const size_t cw_bytes = ctx->hd ? 6 : 4;
    size_t n = frames / 4;
    size_t k;

    if (n > out_cap / cw_bytes)
        n = out_cap / cw_bytes;

    for (k = 0; k < n; k++, pcm += 8, out += cw_bytes) {
        int32_t samples[NB_CHANNELS][4];
        unsigned sample;

        for (sample = 0; sample < 4; sample++) {
            samples[0][sample] = (int32_t)pcm[2 * sample + 0] * 256;
            samples[1][sample] = (int32_t)pcm[2 * sample + 1] * 256;
        }
        encode_one(ctx, samples, out);
    }

    return n * cw_bytes;
}

/*
 * 24-bit input in 32-bit integers: the values aptx_encode() would unpack
 * from the same audio packed as s24le, so they are fed to the filter as
 * they are.
 */
size_t aptx_fast_encode24(struct aptx_context *ctx, const int32_t *pcm, size_t frames,
                          uint8_t *out, size_t out_cap)
{
    const size_t cw_bytes = ctx->hd ? 6 : 4;
    size_t n = frames / 4;
    size_t k;

    if (n > out_cap / cw_bytes)
        n = out_cap / cw_bytes;

    for (k = 0; k < n; k++, pcm += 8, out += cw_bytes) {
        int32_t samples[NB_CHANNELS][4];
        unsigned sample;

        for (sample = 0; sample < 4; sample++) {
            samples[0][sample] = pcm[2 * sample + 0];
            samples[1][sample] = pcm[2 * sample + 1];
        }
        encode_one(ctx, samples, out);
    }

    return n * cw_bytes;
}
