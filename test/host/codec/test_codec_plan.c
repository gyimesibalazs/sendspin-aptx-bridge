/*
 * Packet plans: shape (aptX reference pattern, aptX HD packet size, whole codec units, payload
 * limit) and pacing exactness, at 44.1 and 48 kHz. For each payload limit,
 * ten minutes of packets are simulated; after every packet the summed
 * deadline increments must equal floor(frames_sent * 1e6 / rate), and at
 * the ten-minute mark the sums must be exactly rate * 600 frames and
 * 600000000 us where the pattern period divides it.
 */

#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "codec.h"
#include "codec_priv.h"

#define SIM_SECONDS 600u

/* Run the plan for SIM_SECONDS, checking the drift invariant at every packet. */
static void simulate(const char *what, codec_plan_t *plan, uint32_t unit_frames)
{
    const uint64_t rate = plan->rate_hz;
    const uint64_t target = rate * SIM_SECONDS;
    uint64_t frames = 0, us = 0, packets = 0;
    uint32_t min_inc = UINT32_MAX, max_inc = 0;
    int reported = 0;

    while (frames < target) {
        uint32_t inc;
        uint32_t f = codec_plan_next(plan, &inc);
        if (f == 0 || f % unit_frames != 0 || f > plan->max_frames) {
            if (!reported++) {
                fprintf(stderr, "%s: bad packet of %u frames\n", what, f);
            }
            check_failures++;
            return;
        }
        frames += f;
        us += inc;
        packets++;
        if (inc < min_inc) min_inc = inc;
        if (inc > max_inc) max_inc = inc;
        uint64_t exact = frames * 1000000u / rate;
        if (us != exact && !reported++) {
            fprintf(stderr, "%s: drift after %llu packets: %llu us vs %llu us\n", what,
                    (unsigned long long)packets, (unsigned long long)us, (unsigned long long)exact);
            check_failures++;
        }
    }
    /* Long-run rate: frames per microsecond of schedule equals the plan's rate. */
    uint64_t exact = frames * 1000000u / rate;
    CHECK(us == exact);
    if (frames == target) {
        CHECK(us == (uint64_t)SIM_SECONDS * 1000000u);
    }
    printf("  %-34s %8llu packets, %9llu frames, %10llu us, interval %u..%u us\n", what,
           (unsigned long long)packets, (unsigned long long)frames, (unsigned long long)us,
           min_inc, max_inc);
}

static void aptx_plans(void)
{
    static const uint16_t payload_max[] = { 1005, 895, 679, 675, 672, 671, 668, 660, 339, 7, 4 };
    codec_enc_t *enc = NULL;

    CHECK_EQ(codec_aptx_ops.open(codec_aptx_ops.local_caps, &enc), ESP_OK);

    for (size_t i = 0; i < sizeof(payload_max) / sizeof(payload_max[0]); i++) {
        codec_plan_t plan;
        uint16_t m = payload_max[i];
        char what[64];

        CHECK_EQ(codec_aptx_ops.packet_plan(enc, m, &plan), ESP_OK);
        CHECK(plan.max_payload <= m);
        CHECK_EQ(plan.max_payload % 4, 0);
        CHECK_EQ(plan.rate_hz, 44100);
        if (m >= 672) {
            /* Reference pattern: seven 660-octet packets, one of 672. */
            CHECK_EQ(plan.len, 8);
            for (int k = 0; k < 7; k++) {
                CHECK_EQ(plan.pattern[k], 660);
            }
            CHECK_EQ(plan.pattern[7], 672);
            CHECK_EQ(plan.max_payload, 672);
            CHECK_EQ(plan.max_frames, 672);
        } else {
            /* Largest whole-codeword packet that fits. */
            CHECK_EQ(plan.len, 1);
            CHECK_EQ(plan.pattern[0], m - m % 4);
        }
        snprintf(what, sizeof(what), "aptX payload_max %u", m);
        simulate(what, &plan, 4);

        if (m >= 672) {
            /* 8 packets = 5292 frames = 120 ms exactly; nominal 15 ms each. */
            codec_plan_restart(&plan);
            uint64_t us = 0, fr = 0;
            for (int k = 0; k < 8; k++) {
                uint32_t inc;
                fr += codec_plan_next(&plan, &inc);
                us += inc;
                CHECK(inc >= 14965 && inc <= 15239);
            }
            CHECK_EQ(fr, 5292);
            CHECK_EQ(us, 120000);
        }
    }

    codec_plan_t plan;
    CHECK_EQ(codec_aptx_ops.packet_plan(enc, 3, &plan), ESP_ERR_INVALID_SIZE);
    CHECK_EQ(codec_aptx_ops.packet_plan(enc, 0, &plan), ESP_ERR_INVALID_SIZE);
    codec_aptx_ops.close(enc);
}

#if CODEC_APTX_HD_ENABLED
/*
 * aptX HD: 660-octet packets (110 codewords, 440 frames) when the limit
 * allows, else the largest whole-codeword packet that fits. Every packet is
 * a whole number of 6-octet codewords and within the limit.
 */
static void aptx_hd_plans(void)
{
    /* With the RTP header the limit is audio_mtu + 1 = L2CAP MTU - 12. */
    static const uint16_t payload_max[] = { 1009, 1005, 993, 883, 679, 663, 661, 660, 659, 654,
                                            600, 341, 12, 11, 6 };
    codec_enc_t *enc = NULL;

    CHECK_EQ(codec_aptx_hd_ops.open(codec_aptx_hd_ops.local_caps, &enc), ESP_OK);
    if (enc == NULL) {
        return;
    }

    for (size_t i = 0; i < sizeof(payload_max) / sizeof(payload_max[0]); i++) {
        codec_plan_t plan;
        uint16_t m = payload_max[i];
        char what[64];

        CHECK_EQ(codec_aptx_hd_ops.packet_plan(enc, m, &plan), ESP_OK);
        CHECK_EQ(plan.rate_hz, 44100);
        CHECK(plan.len >= 1 && plan.len <= CODEC_PLAN_PATTERN_MAX);
        CHECK(plan.max_payload <= m);
        CHECK_EQ(plan.max_payload % 6, 0);
        CHECK_EQ(plan.max_frames, plan.max_payload / 6 * 4);
        uint16_t largest = 0;
        for (unsigned k = 0; k < plan.len; k++) {
            uint32_t f = plan.pattern[k];
            uint32_t octets = f / 4 * 6;
            CHECK(f > 0);
            CHECK_EQ(f % 4, 0);
            CHECK(octets <= m);
            CHECK(octets <= plan.max_payload);
            if (plan.pattern[k] > largest) {
                largest = plan.pattern[k];
            }
        }
        CHECK_EQ(largest, plan.max_frames);
        if (m >= 660) {
            /* One 2-DH5 baseband packet: 4 (L2CAP) + 12 (RTP) + 660 <= 679. */
            CHECK_EQ(plan.len, 1);
            CHECK_EQ(plan.pattern[0], 440);
            CHECK_EQ(plan.max_payload, 660);
            CHECK(4 + 12 + plan.max_payload <= 679);
        } else {
            CHECK_EQ(plan.len, 1);
            CHECK_EQ(plan.max_payload, m - m % 6);
            CHECK_EQ(plan.pattern[0], (m - m % 6) / 6 * 4);
        }
        snprintf(what, sizeof(what), "aptX HD payload_max %u", m);
        simulate(what, &plan, 4);

        /* 441 packets of 440 frames = 194040 frames = 4.4 s exactly. */
        if (m >= 660) {
            codec_plan_restart(&plan);
            uint64_t us = 0, fr = 0;
            for (int k = 0; k < 441; k++) {
                uint32_t inc;
                fr += codec_plan_next(&plan, &inc);
                us += inc;
                CHECK(inc == 9977 || inc == 9978);
            }
            CHECK_EQ(fr, 194040);
            CHECK_EQ(us, 4400000);
        }
    }

    codec_plan_t plan;
    CHECK_EQ(codec_aptx_hd_ops.packet_plan(enc, 5, &plan), ESP_ERR_INVALID_SIZE);
    CHECK_EQ(codec_aptx_hd_ops.packet_plan(enc, 0, &plan), ESP_ERR_INVALID_SIZE);
    codec_aptx_hd_ops.close(enc);
}

/* The HD packet size setting: whole codewords, applied at the next open. */
static void aptx_hd_packet_size(void)
{
    CHECK_EQ(codec_aptx_hd_packet_octets(), CODEC_APTX_HD_PKT);
    CHECK_EQ(codec_aptx_hd_set_packet_octets(882), 882);
    CHECK_EQ(codec_aptx_hd_set_packet_octets(887), 882);
    CHECK_EQ(codec_aptx_hd_set_packet_octets(6), 6);
    CHECK_EQ(codec_aptx_hd_set_packet_octets(5), CODEC_APTX_HD_PKT);
    CHECK_EQ(codec_aptx_hd_set_packet_octets(0), CODEC_APTX_HD_PKT);

    codec_enc_t *enc = NULL;
    codec_plan_t plan;
    CHECK_EQ(codec_aptx_hd_set_packet_octets(882), 882);
    CHECK_EQ(codec_aptx_hd_ops.open(codec_aptx_hd_ops.local_caps, &enc), ESP_OK);
    if (enc != NULL) {
        /* 3-DH5: 4 (L2CAP) + 12 (RTP) + 882 <= 1021; 147 codewords, 588 frames. */
        CHECK_EQ(codec_aptx_hd_ops.packet_plan(enc, 1009, &plan), ESP_OK);
        CHECK_EQ(plan.max_payload, 882);
        CHECK_EQ(plan.pattern[0], 588);
        /* A smaller MTU still caps the packet. */
        CHECK_EQ(codec_aptx_hd_ops.packet_plan(enc, 700, &plan), ESP_OK);
        CHECK_EQ(plan.max_payload, 696);
        codec_aptx_hd_ops.close(enc);
    }
    CHECK_EQ(codec_aptx_hd_set_packet_octets(0), CODEC_APTX_HD_PKT);
}
#endif

static esp_a2d_mcc_t sbc_cfg(uint8_t ch, uint8_t blk, uint8_t sb, uint8_t alloc, uint8_t minbp, uint8_t maxbp)
{
    esp_a2d_mcc_t m;
    memset(&m, 0, sizeof(m));
    m.type = ESP_A2D_MCT_SBC;
    m.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_44K;
    m.cie.sbc_info.ch_mode = ch;
    m.cie.sbc_info.block_len = blk;
    m.cie.sbc_info.num_subbands = sb;
    m.cie.sbc_info.alloc_mthd = alloc;
    m.cie.sbc_info.min_bitpool = minbp;
    m.cie.sbc_info.max_bitpool = maxbp;
    return m;
}

static void sbc_plans(void)
{
    struct {
        esp_a2d_mcc_t cfg;
        uint16_t frame_len;
        uint16_t frame_samples;
    } cfgs[] = {
        { sbc_cfg(ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO, ESP_A2D_SBC_CIE_BLOCK_LEN_16,
                  ESP_A2D_SBC_CIE_NUM_SUBBANDS_8, ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS, 2, 53), 119, 128 },
        { sbc_cfg(ESP_A2D_SBC_CIE_CH_MODE_STEREO, ESP_A2D_SBC_CIE_BLOCK_LEN_16,
                  ESP_A2D_SBC_CIE_NUM_SUBBANDS_8, ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS, 2, 35), 82, 128 },
        { sbc_cfg(ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO, ESP_A2D_SBC_CIE_BLOCK_LEN_8,
                  ESP_A2D_SBC_CIE_NUM_SUBBANDS_4, ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR, 2, 53), 62, 32 },
    };
    static const uint16_t payload_max[] = { 1005, 895, 882, 672, 668, 339, 238, 119 };

    for (size_t c = 0; c < sizeof(cfgs) / sizeof(cfgs[0]); c++) {
        codec_enc_t *enc = NULL;
        CHECK_EQ(codec_sbc_ops.open(&cfgs[c].cfg, &enc), ESP_OK);
        if (enc == NULL) {
            continue;
        }
        for (size_t i = 0; i < sizeof(payload_max) / sizeof(payload_max[0]); i++) {
            codec_plan_t plan;
            uint16_t m = payload_max[i];
            uint32_t n = m / cfgs[c].frame_len;
            char what[64];

            if (n == 0) {
                CHECK_EQ(codec_sbc_ops.packet_plan(enc, m, &plan), ESP_ERR_INVALID_SIZE);
                continue;
            }
            if (n > 15) {
                n = 15;
            }
            CHECK_EQ(codec_sbc_ops.packet_plan(enc, m, &plan), ESP_OK);
            CHECK_EQ(plan.len, 1);
            CHECK_EQ(plan.pattern[0], n * cfgs[c].frame_samples);
            CHECK_EQ(plan.max_payload, n * cfgs[c].frame_len);
            CHECK(plan.max_payload <= m);
            snprintf(what, sizeof(what), "SBC cfg %zu payload_max %u (%u fr)", c, m, n);
            simulate(what, &plan, cfgs[c].frame_samples);
        }
        codec_plan_t plan;
        CHECK_EQ(codec_sbc_ops.packet_plan(enc, (uint16_t)(cfgs[c].frame_len - 1), &plan), ESP_ERR_INVALID_SIZE);
        /* 15 frames per packet at most, whatever the MTU. */
        CHECK_EQ(codec_sbc_ops.packet_plan(enc, 4000, &plan), ESP_OK);
        CHECK_EQ(plan.pattern[0], 15 * cfgs[c].frame_samples);
        codec_sbc_ops.close(enc);
    }
}

/* A 48 kHz configuration of a vendor codec: its 48 kHz capability as offered. */
static void aptx_plans_48k(void)
{
    static const uint16_t payload_max[] = { 1005, 895, 679, 675, 672, 671, 668, 660, 339, 7, 4 };
    codec_enc_t *enc = NULL;

    CHECK_EQ(codec_aptx_ops.local_caps_48k->cie.vendor_info.value[0], 0x12);
    CHECK_EQ(codec_aptx_ops.open(codec_aptx_ops.local_caps_48k, &enc), ESP_OK);
    if (enc == NULL) {
        return;
    }
    for (size_t i = 0; i < sizeof(payload_max) / sizeof(payload_max[0]); i++) {
        codec_plan_t plan;
        uint16_t m = payload_max[i];
        char what[64];

        CHECK_EQ(codec_aptx_ops.packet_plan(enc, m, &plan), ESP_OK);
        CHECK_EQ(plan.rate_hz, 48000);
        CHECK(plan.max_payload <= m);
        CHECK_EQ(plan.len, 1);
        if (m >= 672) {
            /* One 672-octet packet every 14 ms; classic aptX has no RTP header, so
             * L2CAP header + payload fit one 2-DH5 baseband packet. */
            CHECK_EQ(plan.pattern[0], 672);
            CHECK_EQ(plan.max_payload, 672);
            CHECK(!codec_aptx_ops.uses_rtp_header);
            CHECK(4 + plan.max_payload <= 679);
        } else {
            CHECK_EQ(plan.pattern[0], m - m % 4);
        }
        snprintf(what, sizeof(what), "aptX 48k payload_max %u", m);
        simulate(what, &plan, 4);
        if (m >= 672) {
            codec_plan_restart(&plan);
            for (int k = 0; k < 10; k++) {
                uint32_t inc;
                CHECK_EQ(codec_plan_next(&plan, &inc), 672);
                CHECK_EQ(inc, 14000);
            }
        }
    }
    codec_aptx_ops.close(enc);
}

#if CODEC_APTX_HD_ENABLED
static void aptx_hd_plans_48k(void)
{
    static const uint16_t payload_max[] = { 1009, 679, 660, 659, 341, 6 };
    codec_enc_t *enc = NULL;

    CHECK_EQ(codec_aptx_hd_ops.local_caps_48k->cie.vendor_info.value[0], 0x12);
    CHECK_EQ(codec_aptx_hd_ops.open(codec_aptx_hd_ops.local_caps_48k, &enc), ESP_OK);
    if (enc == NULL) {
        return;
    }
    for (size_t i = 0; i < sizeof(payload_max) / sizeof(payload_max[0]); i++) {
        codec_plan_t plan;
        uint16_t m = payload_max[i];
        char what[64];

        CHECK_EQ(codec_aptx_hd_ops.packet_plan(enc, m, &plan), ESP_OK);
        CHECK_EQ(plan.rate_hz, 48000);
        CHECK_EQ(plan.len, 1);
        CHECK(plan.max_payload <= m);
        if (m >= 660) {
            CHECK_EQ(plan.pattern[0], 440);
            CHECK_EQ(plan.max_payload, 660);
        } else {
            CHECK_EQ(plan.max_payload, m - m % 6);
        }
        snprintf(what, sizeof(what), "aptX HD 48k payload_max %u", m);
        simulate(what, &plan, 4);
        if (m >= 660) {
            /* 600 packets of 440 frames = 264000 frames = 5.5 s exactly; 9166 or 9167 us each. */
            codec_plan_restart(&plan);
            uint64_t us = 0, fr = 0;
            for (int k = 0; k < 600; k++) {
                uint32_t inc;
                fr += codec_plan_next(&plan, &inc);
                us += inc;
                CHECK(inc == 9166 || inc == 9167);
            }
            CHECK_EQ(fr, 264000);
            CHECK_EQ(us, 5500000);
        }
    }
    codec_aptx_hd_ops.close(enc);
}
#endif

static void sbc_plans_48k(void)
{
    esp_a2d_mcc_t cfg = sbc_cfg(ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO, ESP_A2D_SBC_CIE_BLOCK_LEN_16,
                                ESP_A2D_SBC_CIE_NUM_SUBBANDS_8, ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS, 2, 53);
    cfg.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_48K;
    CHECK_EQ(codec_sbc_ops.local_caps_48k->cie.sbc_info.samp_freq, ESP_A2D_SBC_CIE_SF_48K);
    codec_enc_t *enc = NULL;
    CHECK_EQ(codec_sbc_ops.open(&cfg, &enc), ESP_OK);
    if (enc == NULL) {
        return;
    }
    static const uint16_t payload_max[] = { 1005, 895, 668, 119 };
    for (size_t i = 0; i < sizeof(payload_max) / sizeof(payload_max[0]); i++) {
        codec_plan_t plan;
        uint16_t m = payload_max[i];
        uint32_t n = m / 119;
        char what[64];
        if (n > 15) {
            n = 15;
        }
        CHECK_EQ(codec_sbc_ops.packet_plan(enc, m, &plan), ESP_OK);
        CHECK_EQ(plan.rate_hz, 48000);
        CHECK_EQ(plan.pattern[0], n * 128);
        CHECK_EQ(plan.max_payload, n * 119);
        snprintf(what, sizeof(what), "SBC 48k payload_max %u (%u fr)", m, n);
        simulate(what, &plan, 128);
    }
    codec_sbc_ops.close(enc);
}

int main(void)
{
    aptx_plans();
    aptx_plans_48k();
#if CODEC_APTX_HD_ENABLED
    aptx_hd_plans_48k();
#endif
    sbc_plans_48k();
#if CODEC_APTX_HD_ENABLED
    aptx_hd_plans();
    aptx_hd_packet_size();
#endif
    sbc_plans();

    /* Pacer: restart clears the carried remainder. */
    codec_plan_t p;
    memset(&p, 0, sizeof(p));
    p.pattern[0] = 1;
    p.len = 1;
    p.max_frames = 1;
    p.rate_hz = 44100;
    uint32_t inc, sum = 0;
    for (int i = 0; i < 44100; i++) {
        codec_plan_next(&p, &inc);
        sum += inc;
    }
    CHECK_EQ(sum, 1000000);
    CHECK_EQ(p.us_rem, 0);
    codec_plan_next(&p, &inc);
    CHECK(p.us_rem != 0);
    codec_plan_restart(&p);
    CHECK_EQ(p.us_rem, 0);
    CHECK_EQ(p.pos, 0);

    return check_result(CODEC_APTX_HD_ENABLED ? "codec.packet_plan" : "codec.packet_plan_nohd");
}
