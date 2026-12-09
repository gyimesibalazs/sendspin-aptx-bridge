/*
 * SBC back end logic with the encoder library stubbed: local capability,
 * configuration parsing and bitpool choice, frame length formula, and the
 * encode() bookkeeping (whole frames, number_frame, 15-frame cap, short
 * output buffers).
 */

#include <stdlib.h>
#include <string.h>

#include "check.h"
#include "codec.h"
#include "codec_priv.h"
#include "sbc_lib_stub.h"

static esp_a2d_mcc_t cfg(uint8_t sf, uint8_t ch, uint8_t blk, uint8_t sb, uint8_t alloc, uint8_t minbp, uint8_t maxbp)
{
    esp_a2d_mcc_t m;
    memset(&m, 0, sizeof(m));
    m.type = ESP_A2D_MCT_SBC;
    m.cie.sbc_info.samp_freq = sf;
    m.cie.sbc_info.ch_mode = ch;
    m.cie.sbc_info.block_len = blk;
    m.cie.sbc_info.num_subbands = sb;
    m.cie.sbc_info.alloc_mthd = alloc;
    m.cie.sbc_info.min_bitpool = minbp;
    m.cie.sbc_info.max_bitpool = maxbp;
    return m;
}

#define SF44  ESP_A2D_SBC_CIE_SF_44K
#define JS    ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO
#define ST    ESP_A2D_SBC_CIE_CH_MODE_STEREO
#define DU    ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL
#define MO    ESP_A2D_SBC_CIE_CH_MODE_MONO
#define B16   ESP_A2D_SBC_CIE_BLOCK_LEN_16
#define B12   ESP_A2D_SBC_CIE_BLOCK_LEN_12
#define B8    ESP_A2D_SBC_CIE_BLOCK_LEN_8
#define B4    ESP_A2D_SBC_CIE_BLOCK_LEN_4
#define S8    ESP_A2D_SBC_CIE_NUM_SUBBANDS_8
#define S4    ESP_A2D_SBC_CIE_NUM_SUBBANDS_4
#define LOUD  ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS
#define SNR   ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR

int main(void)
{
    /* Local capability. */
    const esp_a2d_cie_sbc_t *lc = &codec_sbc_ops.local_caps->cie.sbc_info;
    CHECK_EQ(codec_sbc_ops.local_caps->type, ESP_A2D_MCT_SBC);
    CHECK_EQ(lc->samp_freq, SF44);
    /* everything open() accepts, plus mono (mandatory for an A2DP source) */
    CHECK_EQ(lc->ch_mode, JS | ST | DU | MO);
    CHECK_EQ(lc->block_len, B16 | B12 | B8 | B4);
    CHECK_EQ(lc->num_subbands, S8 | S4);
    CHECK_EQ(lc->alloc_mthd, LOUD | SNR);
    CHECK_EQ(lc->min_bitpool, 2);
    CHECK_EQ(lc->max_bitpool, 53);
    CHECK(codec_sbc_ops.uses_rtp_header);
    /* The 48 kHz capability differs in the rate only. */
    {
        esp_a2d_mcc_t a = *codec_sbc_ops.local_caps, b = *codec_sbc_ops.local_caps_48k;
        CHECK_EQ(b.cie.sbc_info.samp_freq, ESP_A2D_SBC_CIE_SF_48K);
        CHECK_EQ(codec_cfg_rate(&b), 48000);
        b.cie.sbc_info.samp_freq = a.cie.sbc_info.samp_freq;
        CHECK(memcmp(&a, &b, sizeof(a)) == 0);
        CHECK(codec_local_caps(&codec_sbc_ops, 48000) == codec_sbc_ops.local_caps_48k);
        CHECK(codec_local_caps(&codec_sbc_ops, 44100) == codec_sbc_ops.local_caps);
        CHECK_EQ(codec_cfg_rate(&a), 44100);
    }

    /* Frame length (A2DP spec 12.9); 119 and 83 are the well-known
     * 44.1 kHz joint stereo high/middle quality frame sizes. */
    CHECK_EQ(codec_sbc_frame_len(JS, 16, 8, 53), 119);
    CHECK_EQ(codec_sbc_frame_len(JS, 16, 8, 35), 83);
    CHECK_EQ(codec_sbc_frame_len(ST, 16, 8, 53), 118);
    CHECK_EQ(codec_sbc_frame_len(DU, 16, 8, 53), 224);
    CHECK_EQ(codec_sbc_frame_len(MO, 16, 8, 31), 70);
    CHECK_EQ(codec_sbc_frame_len(JS, 8, 4, 53), 62);
    CHECK_EQ(codec_sbc_frame_len(JS, 4, 4, 2), 10);

    /* Configuration parsing and bitpool choice. */
    struct {
        const char *what;
        esp_a2d_mcc_t c;
        esp_err_t err;
        uint8_t bitpool, blocks, subbands, loudness;
        uint16_t frame_len;
    } t[] = {
        { "default",            cfg(SF44, JS, B16, S8, LOUD, 2, 53),  ESP_OK, 53, 16, 8, 1, 119 },
        { "peer max 250",       cfg(SF44, JS, B16, S8, LOUD, 2, 250), ESP_OK, 53, 16, 8, 1, 119 },
        { "peer max 35",        cfg(SF44, JS, B16, S8, LOUD, 2, 35),  ESP_OK, 35, 16, 8, 1, 83 },
        { "stereo",             cfg(SF44, ST, B16, S8, LOUD, 2, 53),  ESP_OK, 53, 16, 8, 1, 118 },
        { "dual channel",       cfg(SF44, DU, B16, S8, LOUD, 2, 53),  ESP_OK, 53, 16, 8, 1, 224 },
        { "SNR, 12 blocks, 4 sb", cfg(SF44, JS, B12, S4, SNR, 2, 40), ESP_OK, 40, 12, 4, 0, 0 },
        { "min above 53",       cfg(SF44, JS, B16, S8, LOUD, 54, 60), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "max below 2",        cfg(SF44, JS, B16, S8, LOUD, 1, 1),   ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "min above max",      cfg(SF44, JS, B16, S8, LOUD, 40, 30), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "48 kHz",             cfg(ESP_A2D_SBC_CIE_SF_48K, JS, B16, S8, LOUD, 2, 53), ESP_OK, 53, 16, 8, 1, 119 },
        { "32 kHz",             cfg(ESP_A2D_SBC_CIE_SF_32K, JS, B16, S8, LOUD, 2, 53), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "two rates",          cfg(SF44 | ESP_A2D_SBC_CIE_SF_48K, JS, B16, S8, LOUD, 2, 53), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "mono",               cfg(SF44, MO, B16, S8, LOUD, 2, 53),  ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "two channel modes",  cfg(SF44, JS | ST, B16, S8, LOUD, 2, 53), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "two block lengths",  cfg(SF44, JS, B16 | B8, S8, LOUD, 2, 53), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "two subband counts", cfg(SF44, JS, B16, S8 | S4, LOUD, 2, 53), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
        { "two allocations",    cfg(SF44, JS, B16, S8, LOUD | SNR, 2, 53), ESP_ERR_NOT_SUPPORTED, 0, 0, 0, 0, 0 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        codec_enc_t *enc = NULL;
        unsigned opens = sbc_stub.open_count;
        esp_err_t err = codec_sbc_ops.open(&t[i].c, &enc);
        if (err != t[i].err) {
            fprintf(stderr, "open(%s) = 0x%x, expected 0x%x\n", t[i].what, err, t[i].err);
            check_failures++;
        }
        if (err != ESP_OK) {
            CHECK(enc == NULL);
            CHECK_EQ(sbc_stub.open_count, opens);
            continue;
        }
        const codec_sbc_params_t *p = &sbc_stub.opened;
        CHECK_EQ(p->bitpool, t[i].bitpool);
        CHECK_EQ(p->blocks, t[i].blocks);
        CHECK_EQ(p->subbands, t[i].subbands);
        CHECK_EQ(p->loudness, t[i].loudness);
        CHECK_EQ(p->channels, 2);
        CHECK_EQ(p->rate_hz, t[i].c.cie.sbc_info.samp_freq == ESP_A2D_SBC_CIE_SF_48K ? 48000u : 44100u);
        CHECK_EQ(p->ch_mode, t[i].c.cie.sbc_info.ch_mode);
        CHECK_EQ(p->frame_samples, t[i].blocks * t[i].subbands);
        CHECK_EQ(p->frame_len, codec_sbc_frame_len(p->ch_mode, p->blocks, p->subbands, p->bitpool));
        if (t[i].frame_len) {
            CHECK_EQ(p->frame_len, t[i].frame_len);
        }
        codec_sbc_ops.close(enc);
    }

    /* Every single-valued configuration inside the registered capability
     * opens, except mono: the capability lists mono only because A2DP
     * requires it of a source. */
    {
        static const uint8_t chs[] = { JS, ST, DU, MO };
        static const uint8_t blks[] = { B16, B12, B8, B4 };
        static const uint8_t sbs[] = { S8, S4 };
        static const uint8_t als[] = { LOUD, SNR };
        unsigned opened = 0;
        for (size_t a = 0; a < sizeof(chs); a++) {
            for (size_t b = 0; b < sizeof(blks); b++) {
                for (size_t c = 0; c < sizeof(sbs); c++) {
                    for (size_t d = 0; d < sizeof(als); d++) {
                        CHECK((lc->ch_mode & chs[a]) && (lc->block_len & blks[b]) &&
                              (lc->num_subbands & sbs[c]) && (lc->alloc_mthd & als[d]));
                        esp_a2d_mcc_t m = cfg(SF44, chs[a], blks[b], sbs[c], als[d], lc->min_bitpool,
                                              lc->max_bitpool);
                        codec_enc_t *enc = NULL;
                        esp_err_t err = codec_sbc_ops.open(&m, &enc);
                        if (chs[a] == MO) {
                            CHECK_EQ(err, ESP_ERR_NOT_SUPPORTED);
                            continue;
                        }
                        CHECK_EQ(err, ESP_OK);
                        if (err == ESP_OK) {
                            const codec_sbc_params_t *p = &sbc_stub.opened;
                            CHECK_EQ(p->frame_len,
                                     codec_sbc_frame_len(chs[a], p->blocks, p->subbands, p->bitpool));
                            codec_plan_t plan;
                            CHECK_EQ(codec_sbc_ops.packet_plan(enc, codec_payload_max(&codec_sbc_ops, 882), &plan),
                                     ESP_OK);
                            CHECK_EQ(plan.pattern[0] % p->frame_samples, 0);
                            codec_sbc_ops.close(enc);
                            opened++;
                        }
                    }
                }
            }
        }
        CHECK_EQ(opened, 3u * 4u * 2u * 2u);
    }

    /* Not SBC: argument error. Library failure is passed on. */
    {
        esp_a2d_mcc_t v;
        codec_enc_t *enc = NULL;
        memset(&v, 0, sizeof(v));
        v.type = ESP_A2D_MCT_NON_A2DP;
        CHECK_EQ(codec_sbc_ops.open(&v, &enc), ESP_ERR_INVALID_ARG);
        sbc_stub.fail_open = 1;
        esp_a2d_mcc_t c = cfg(SF44, JS, B16, S8, LOUD, 2, 53);
        CHECK_EQ(codec_sbc_ops.open(&c, &enc), ESP_ERR_NO_MEM);
        CHECK(enc == NULL);
        sbc_stub.fail_open = 0;
    }

    /* encode(): one packet as planned for an 882-octet limit. */
    {
        esp_a2d_mcc_t c = cfg(SF44, JS, B16, S8, LOUD, 2, 53);
        codec_enc_t *enc = NULL;
        codec_plan_t plan;
        static int16_t pcm[4000 * 2];
        static uint8_t out[4096];
        uint32_t consumed, inc;
        uint16_t nf;

        CHECK_EQ(codec_sbc_ops.open(&c, &enc), ESP_OK);
        CHECK_EQ(codec_sbc_ops.packet_plan(enc, 882, &plan), ESP_OK);
        uint32_t f = codec_plan_next(&plan, &inc);
        CHECK_EQ(f, 7 * 128);
        CHECK_EQ(inc, 20317); /* 896 / 44100 s */

        int n = codec_sbc_ops.encode(enc, pcm, f, out, plan.max_payload, &consumed, &nf);
        CHECK_EQ(n, 7 * 119);
        CHECK_EQ(consumed, 896);
        CHECK_EQ(nf, 7);
        for (int k = 0; k < 7; k++) {
            CHECK_EQ(out[k * 119], 0x9C);
            CHECK_EQ(out[k * 119 + 1], k);
        }

        /* Not a whole number of SBC frames: the remainder is left. */
        n = codec_sbc_ops.encode(enc, pcm, 300, out, sizeof(out), &consumed, &nf);
        CHECK_EQ(n, 2 * 119);
        CHECK_EQ(consumed, 256);
        CHECK_EQ(nf, 2);

        /* Output room for 3 frames only. */
        n = codec_sbc_ops.encode(enc, pcm, 896, out, 3 * 119 + 100, &consumed, &nf);
        CHECK_EQ(n, 3 * 119);
        CHECK_EQ(consumed, 384);
        CHECK_EQ(nf, 3);

        /* Never more than 15 frames per packet. */
        n = codec_sbc_ops.encode(enc, pcm, 4000, out, sizeof(out), &consumed, &nf);
        CHECK_EQ(nf, 15);
        CHECK_EQ(consumed, 15 * 128);
        CHECK_EQ(n, 15 * 119);

        /* Less than one frame of input or output: nothing. */
        n = codec_sbc_ops.encode(enc, pcm, 127, out, sizeof(out), &consumed, &nf);
        CHECK_EQ(n, 0);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(nf, 0);
        n = codec_sbc_ops.encode(enc, pcm, 128, out, 118, &consumed, &nf);
        CHECK_EQ(n, 0);

        unsigned resets = sbc_stub.reset_count;
        codec_sbc_ops.reset(enc);
        CHECK_EQ(sbc_stub.reset_count, resets + 1);
        unsigned closes = sbc_stub.close_count;
        codec_sbc_ops.close(enc);
        CHECK_EQ(sbc_stub.close_count, closes + 1);
    }

    return check_result("codec.sbc");
}
