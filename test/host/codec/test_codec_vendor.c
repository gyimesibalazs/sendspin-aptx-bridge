/*
 * Vendor codec operations (select_cfg, cfg_in_caps, no_rtp_hdr), back-end
 * lookup and aptX / aptX HD open() against tables of peer capabilities, and
 * the aptX HD encoder's open/reset/close behaviour. Built twice: with aptX HD
 * (CODEC_APTX_HD_ENABLED) and without it, where aptX HD must be refused like
 * any unknown vendor codec.
 */

#include <stdlib.h>
#include <string.h>

#include "aptx16.h"
#include "check.h"
#include "codec.h"
#include "codec_priv.h"

static esp_a2d_mcc_t vendor(const uint8_t vid[4], const uint8_t cid[2], const uint8_t *value, uint8_t len)
{
    esp_a2d_mcc_t m;
    memset(&m, 0xA5, sizeof(m)); /* garbage outside the used octets */
    m.type = ESP_A2D_MCT_NON_A2DP;
    memcpy(m.cie.vendor_info.vendor_id, vid, 4);
    memcpy(m.cie.vendor_info.codec_id, cid, 2);
    m.cie.vendor_info.value_len = len;
    if (len) {
        memcpy(m.cie.vendor_info.value, value, len);
    }
    return m;
}

static const uint8_t APTX_VID[4] = { 0x4F, 0x00, 0x00, 0x00 };
static const uint8_t APTX_CID[2] = { 0x01, 0x00 };
static const uint8_t HD_VID[4] = { 0xD7, 0x00, 0x00, 0x00 };
static const uint8_t HD_CID[2] = { 0x24, 0x00 };
static const uint8_t LDAC_VID[4] = { 0x2D, 0x01, 0x00, 0x00 };
static const uint8_t LDAC_CID[2] = { 0xAA, 0x00 };

static esp_a2d_mcc_t aptx(uint8_t v)
{
    return vendor(APTX_VID, APTX_CID, &v, 1);
}

/* aptX HD capability or configuration: rate/channel octet, then reserved octets. */
static inline esp_a2d_mcc_t hd5(uint8_t v, uint8_t r0, uint8_t r3)
{
    const uint8_t value[5] = { v, r0, 0, 0, r3 };
    return vendor(HD_VID, HD_CID, value, 5);
}

static inline esp_a2d_mcc_t hdn(uint8_t v, uint8_t len)
{
    uint8_t value[11] = { v };
    return vendor(HD_VID, HD_CID, value, len);
}

#if CODEC_APTX_HD_ENABLED
static void hd_tests(void);
#endif

struct select_case {
    const char *what;
    esp_a2d_mcc_t peer;
    bool ok;
};

int main(void)
{
    const esp_a2d_mcc_t *local = codec_aptx_ops.local_caps;

    /* 24 -> 16 bits for SBC and classic aptX: rounded to nearest, top saturated, in place. */
    {
        int32_t v[] = { 0, 127, 128, -128, -129, 255, 256, 0x7FFF7F, 0x7FFF80, 0x7FFFFF, -0x800000, -0x7FFF80, 0x1234 };
        const int16_t want[] = { 0, 0, 1, 0, -1, 1, 1, 32767, 32767, 32767, -32768, -32767, 0x12 };
        size_t n = sizeof(v) / sizeof(v[0]);
        codec_pcm_s24_to_s16(v, n);
        const int16_t *o = (const int16_t *)v;
        for (size_t i = 0; i < n; i++) {
            if (o[i] != want[i]) {
                fprintf(stderr, "s24_to_s16[%zu] = %d, expected %d\n", i, o[i], want[i]);
                check_failures++;
            }
        }
    }

    /* Local capability: aptX, 44.1 kHz stereo only, IDs LSB first. */
    CHECK_EQ(local->type, ESP_A2D_MCT_NON_A2DP);
    CHECK(memcmp(local->cie.vendor_info.vendor_id, APTX_VID, 4) == 0);
    CHECK(memcmp(local->cie.vendor_info.codec_id, APTX_CID, 2) == 0);
    CHECK_EQ(local->cie.vendor_info.value_len, 1);
    CHECK_EQ(local->cie.vendor_info.value[0], 0x22);

    const uint8_t hd_value[5] = { 0x22, 0, 0, 0, 0 };
    const uint8_t ldac_value[6] = { 0x3F, 0x07, 0x3F, 0, 0, 0 };
    const uint8_t two[2] = { 0x22, 0x00 };
    esp_a2d_mcc_t sbc_peer = *codec_sbc_ops.local_caps;
    esp_a2d_mcc_t wrong_codec_id = vendor(APTX_VID, HD_CID, two, 1);
    esp_a2d_mcc_t no_value = vendor(APTX_VID, APTX_CID, NULL, 0);

    struct select_case cases[] = {
        { "44.1 stereo",                 aptx(0x22), true },
        { "44.1 + 48 stereo",            aptx(0x32), true },
        { "all rates stereo",            aptx(0xF2), true },
        { "44.1 mono + stereo",          aptx(0x23), true },
        { "48 kHz only",                 aptx(0x12), false },
        { "32 + 48 kHz",                 aptx(0x52), false },
        { "44.1 mono only",              aptx(0x21), false },
        { "no rate bits",                aptx(0x02), false },
        { "aptX with two value octets",  vendor(APTX_VID, APTX_CID, two, 2), true },
        { "aptX without value octets",   no_value, false },
        { "aptX HD",                     vendor(HD_VID, HD_CID, hd_value, 5), false },
        { "LDAC",                        vendor(LDAC_VID, LDAC_CID, ldac_value, 6), false },
        { "aptX vendor, other codec ID", wrong_codec_id, false },
        { "SBC endpoint",                sbc_peer, false },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int rep = 0; rep < 2; rep++) { /* same answer on every call */
            esp_a2d_mcc_t cfg;
            memset(&cfg, rep ? 0x00 : 0xFF, sizeof(cfg));
            bool ok = codec_vendor_select_cfg(local, &cases[i].peer, &cfg);
            if (ok != cases[i].ok) {
                fprintf(stderr, "select_cfg(%s) = %d, expected %d\n", cases[i].what, ok, cases[i].ok);
                check_failures++;
                continue;
            }
            if (ok) {
                CHECK_EQ(cfg.type, ESP_A2D_MCT_NON_A2DP);
                CHECK(memcmp(cfg.cie.vendor_info.vendor_id, APTX_VID, 4) == 0);
                CHECK(memcmp(cfg.cie.vendor_info.codec_id, APTX_CID, 2) == 0);
                CHECK_EQ(cfg.cie.vendor_info.value_len, 1);
                CHECK_EQ(cfg.cie.vendor_info.value[0], 0x22);
                /* What select_cfg picks must pass cfg_in_caps and open(). */
                CHECK(codec_vendor_cfg_in_caps(local, &cfg));
                codec_enc_t *enc = NULL;
                CHECK_EQ(codec_aptx_ops.open(&cfg, &enc), ESP_OK);
                codec_aptx_ops.close(enc);
            }
        }
    }

    /* A local capability that is not aptX never matches. */
    {
        esp_a2d_mcc_t hd_local = vendor(HD_VID, HD_CID, hd_value, 5), cfg;
        esp_a2d_mcc_t peer = aptx(0x22);
        CHECK(!codec_vendor_select_cfg(&hd_local, &peer, &cfg));
        CHECK(!codec_vendor_select_cfg(NULL, &peer, &cfg));
        CHECK(!codec_vendor_select_cfg(local, NULL, &cfg));
        CHECK(!codec_vendor_select_cfg(local, &peer, NULL));
    }

    /* cfg_in_caps: single-valued and inside the local capability. */
    {
        struct { const char *what; esp_a2d_mcc_t cfg; bool ok; } t[] = {
            { "44.1 stereo",         aptx(0x22), true },
            { "48 stereo",           aptx(0x12), false },
            { "44.1 mono",           aptx(0x21), false },
            { "two rates",           aptx(0x32), false },
            { "two channel modes",   aptx(0x23), false },
            { "no channel mode",     aptx(0x20), false },
            { "no rate",             aptx(0x02), false },
            { "two value octets",    vendor(APTX_VID, APTX_CID, two, 2), false },
            { "aptX HD",             vendor(HD_VID, HD_CID, hd_value, 5), false },
            { "SBC",                 sbc_peer, false },
        };
        for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            bool ok = codec_vendor_cfg_in_caps(local, &t[i].cfg);
            if (ok != t[i].ok) {
                fprintf(stderr, "cfg_in_caps(%s) = %d, expected %d\n", t[i].what, ok, t[i].ok);
                check_failures++;
            }
        }
    }

    /* no_rtp_hdr: only classic aptX goes without the RTP header. */
    {
        esp_a2d_mcc_t a = aptx(0x22), hd = vendor(HD_VID, HD_CID, hd_value, 5);
        CHECK(codec_vendor_no_rtp_hdr(&a));
        CHECK(!codec_vendor_no_rtp_hdr(&hd));
        CHECK(!codec_vendor_no_rtp_hdr(&sbc_peer));
        CHECK(codec_vendor_ops.select_cfg == codec_vendor_select_cfg);
        CHECK(codec_vendor_ops.cfg_in_caps == codec_vendor_cfg_in_caps);
        CHECK(codec_vendor_ops.no_rtp_hdr == codec_vendor_no_rtp_hdr);
    }

    /* Back-end lookup. */
    {
        esp_a2d_mcc_t a = aptx(0x22), hd = vendor(HD_VID, HD_CID, hd_value, 5), aac;
        memset(&aac, 0, sizeof(aac));
        aac.type = ESP_A2D_MCT_M24;
        CHECK(codec_for_mcc(&a) == &codec_aptx_ops);
        CHECK(codec_for_mcc(&sbc_peer) == &codec_sbc_ops);
#if CODEC_APTX_HD_ENABLED
        CHECK(codec_for_mcc(&hd) == &codec_aptx_hd_ops);
#else
        CHECK(codec_for_mcc(&hd) == NULL);
#endif
        CHECK(codec_for_mcc(&aac) == NULL);
        CHECK(codec_for_mcc(NULL) == NULL);
    }

    /* aptX open(): 44.1 or 48 kHz stereo; wrong codec is an argument error. */
    {
        esp_a2d_mcc_t c48 = aptx(0x12), c32 = aptx(0x42), cboth = aptx(0x32), cmono = aptx(0x21);
        codec_enc_t *enc = NULL;
        CHECK_EQ(codec_aptx_ops.open(&c48, &enc), ESP_OK);
        codec_aptx_ops.close(enc);
        CHECK_EQ(codec_cfg_rate(&c48), 48000);
        enc = (codec_enc_t *)&enc;
        CHECK_EQ(codec_aptx_ops.open(&c32, &enc), ESP_ERR_NOT_SUPPORTED);
        CHECK(enc == NULL);
        CHECK_EQ(codec_aptx_ops.open(&cboth, &enc), ESP_ERR_NOT_SUPPORTED);
        CHECK(codec_aptx_ops.encode_s24 == NULL);
        CHECK_EQ(codec_aptx_ops.open(&cmono, &enc), ESP_ERR_NOT_SUPPORTED);
        CHECK_EQ(codec_aptx_ops.open(&sbc_peer, &enc), ESP_ERR_INVALID_ARG);
        CHECK(!codec_aptx_ops.uses_rtp_header);
        CHECK_EQ(codec_payload_max(&codec_aptx_ops, 882), 895);
        CHECK_EQ(codec_payload_max(&codec_sbc_ops, 882), 882);
    }

    /* Wire order of the SBC bit-fields: octet 0 = samp_freq << 4 | ch_mode. */
    {
        const uint8_t wire[4] = { 0x21, 0x15, 2, 53 };
        esp_a2d_cie_sbc_t s;
        memcpy(&s, wire, sizeof(s));
        CHECK_EQ(s.samp_freq, ESP_A2D_SBC_CIE_SF_44K);
        CHECK_EQ(s.ch_mode, ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO);
        CHECK_EQ(s.block_len, ESP_A2D_SBC_CIE_BLOCK_LEN_16);
        CHECK_EQ(s.num_subbands, ESP_A2D_SBC_CIE_NUM_SUBBANDS_8);
        CHECK_EQ(s.alloc_mthd, ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS);
        CHECK_EQ(s.min_bitpool, 2);
        CHECK_EQ(s.max_bitpool, 53);
    }

    /* 48 kHz: local capability 0x12; a speaker with both rates gets 48 kHz. */
    {
        const esp_a2d_mcc_t *l48 = codec_aptx_ops.local_caps_48k;
        CHECK_EQ(l48->cie.vendor_info.value_len, 1);
        CHECK_EQ(l48->cie.vendor_info.value[0], 0x12);
        CHECK(codec_local_caps(&codec_aptx_ops, 48000) == l48);
        CHECK(codec_local_caps(&codec_aptx_ops, 44100) == local);
        struct { const char *what; uint8_t peer; bool ok; } t[] = {
            { "44.1 + 48", 0x32, true }, { "48 only", 0x12, true }, { "all rates", 0xF2, true },
            { "44.1 only", 0x22, false }, { "48 mono", 0x11, false },
        };
        for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            esp_a2d_mcc_t peer = aptx(t[i].peer), cfg;
            bool ok = codec_vendor_select_cfg(l48, &peer, &cfg);
            if (ok != t[i].ok) {
                fprintf(stderr, "48k select_cfg(%s) = %d, expected %d\n", t[i].what, ok, t[i].ok);
                check_failures++;
                continue;
            }
            if (ok) {
                CHECK_EQ(cfg.cie.vendor_info.value[0], 0x12);
                CHECK(codec_vendor_cfg_in_caps(l48, &cfg));
                CHECK(!codec_vendor_cfg_in_caps(local, &cfg));
                CHECK_EQ(codec_cfg_rate(&cfg), 48000);
            }
        }
        /* A local capability with both rates prefers 48 kHz. */
        esp_a2d_mcc_t both = aptx(0x32), peer = aptx(0x32), cfg;
        CHECK(codec_vendor_select_cfg(&both, &peer, &cfg));
        CHECK_EQ(cfg.cie.vendor_info.value[0], 0x12);
        peer = aptx(0x22);
        CHECK(codec_vendor_select_cfg(&both, &peer, &cfg));
        CHECK_EQ(cfg.cie.vendor_info.value[0], 0x22);
    }

#if CODEC_APTX_HD_ENABLED
    hd_tests();
    return check_result("codec.vendor_ops");
#else
    /* Without aptX HD: an aptX HD local capability or peer is refused everywhere. */
    {
        esp_a2d_mcc_t hd_local = hd5(0x22, 0, 0), hd_peer = hd5(0x32, 0, 0), cfg;
        CHECK(!codec_vendor_select_cfg(&hd_local, &hd_peer, &cfg));
        CHECK(!codec_vendor_cfg_in_caps(&hd_local, &hd_local));
        CHECK(!codec_vendor_no_rtp_hdr(&hd_local));
        CHECK(codec_for_mcc(&hd_local) == NULL);
    }
    return check_result("codec.vendor_ops_nohd");
#endif
}

#if CODEC_APTX_HD_ENABLED
static void hd_tests(void)
{
    const esp_a2d_mcc_t *local = codec_aptx_hd_ops.local_caps;
    const esp_a2d_mcc_t *aptx_local = codec_aptx_ops.local_caps;
    esp_a2d_mcc_t sbc_peer = *codec_sbc_ops.local_caps;
    const uint8_t ldac_value[6] = { 0x3F, 0x07, 0x3F, 0, 0, 0 };

    /* Local capability: aptX HD, 44.1 kHz stereo, reserved octets zero. */
    CHECK_EQ(local->type, ESP_A2D_MCT_NON_A2DP);
    CHECK(memcmp(local->cie.vendor_info.vendor_id, HD_VID, 4) == 0);
    CHECK(memcmp(local->cie.vendor_info.codec_id, HD_CID, 2) == 0);
    CHECK_EQ(local->cie.vendor_info.value_len, 5);
    {
        const uint8_t want[5] = { 0x22, 0, 0, 0, 0 };
        CHECK(memcmp(local->cie.vendor_info.value, want, 5) == 0);
    }
    CHECK(codec_aptx_hd_ops.uses_rtp_header);
    CHECK_EQ(codec_aptx_hd_ops.audio_mtu_extra, 1);
    /* audio_mtu 882 = L2CAP MTU 895 - 12 - 1; with the RTP header the payload is 895 - 12. */
    CHECK_EQ(codec_payload_max(&codec_aptx_hd_ops, 882), 883);

    /* select_cfg against peer capabilities. */
    struct select_case cases[] = {
        { "HD 44.1 stereo",                  hd5(0x22, 0, 0), true },
        { "HD 44.1 + 48 stereo (speaker)",   hd5(0x32, 0, 0), true },
        { "HD all rates stereo",             hd5(0xF2, 0, 0), true },
        { "HD 44.1 mono + stereo",           hd5(0x23, 0, 0), true },
        { "HD reserved bits set by peer",    hd5(0x32, 0x80, 0x01), true },
        { "HD 48 kHz only",                  hd5(0x12, 0, 0), false },
        { "HD 44.1 mono only",               hd5(0x21, 0, 0), false },
        { "HD 48 kHz mono",                  hd5(0x11, 0, 0), false },
        { "HD no rate bits",                 hd5(0x02, 0, 0), false },
        { "HD one value octet",              hdn(0x22, 1), false },
        { "HD four value octets",            hdn(0x22, 4), false },
        { "HD six value octets",             hdn(0x22, 6), false },
        { "HD without value octets",         hdn(0x22, 0), false },
        { "classic aptX",                    aptx(0x22), false },
        { "LDAC",                            vendor(LDAC_VID, LDAC_CID, ldac_value, 6), false },
        { "HD vendor, aptX codec ID",        vendor(HD_VID, APTX_CID, ldac_value, 5), false },
        { "aptX vendor, HD codec ID",        vendor(APTX_VID, HD_CID, ldac_value, 5), false },
        { "SBC endpoint",                    sbc_peer, false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        for (int rep = 0; rep < 2; rep++) {
            esp_a2d_mcc_t cfg;
            memset(&cfg, rep ? 0x00 : 0xFF, sizeof(cfg));
            bool ok = codec_vendor_select_cfg(local, &cases[i].peer, &cfg);
            if (ok != cases[i].ok) {
                fprintf(stderr, "HD select_cfg(%s) = %d, expected %d\n", cases[i].what, ok, cases[i].ok);
                check_failures++;
                continue;
            }
            if (ok) {
                const uint8_t want[5] = { 0x22, 0, 0, 0, 0 };
                CHECK_EQ(cfg.type, ESP_A2D_MCT_NON_A2DP);
                CHECK(memcmp(cfg.cie.vendor_info.vendor_id, HD_VID, 4) == 0);
                CHECK(memcmp(cfg.cie.vendor_info.codec_id, HD_CID, 2) == 0);
                CHECK_EQ(cfg.cie.vendor_info.value_len, 5);
                CHECK(memcmp(cfg.cie.vendor_info.value, want, 5) == 0);
                CHECK(codec_vendor_cfg_in_caps(local, &cfg));
                CHECK(!codec_vendor_no_rtp_hdr(&cfg));
                CHECK(codec_for_mcc(&cfg) == &codec_aptx_hd_ops);
                codec_enc_t *enc = NULL;
                CHECK_EQ(codec_aptx_hd_ops.open(&cfg, &enc), ESP_OK);
                codec_aptx_hd_ops.close(enc);
            }
        }
    }

    /* Both vendor codecs registered: each local endpoint only matches its own codec. */
    {
        esp_a2d_mcc_t peer_aptx = aptx(0x32), peer_hd = hd5(0x32, 0, 0), cfg;

        CHECK(codec_vendor_select_cfg(aptx_local, &peer_aptx, &cfg));
        CHECK(memcmp(cfg.cie.vendor_info.vendor_id, APTX_VID, 4) == 0);
        CHECK_EQ(cfg.cie.vendor_info.value_len, 1);
        CHECK(codec_vendor_no_rtp_hdr(&cfg));
        CHECK(codec_for_mcc(&cfg) == &codec_aptx_ops);
        CHECK(!codec_vendor_cfg_in_caps(local, &cfg));

        CHECK(codec_vendor_select_cfg(local, &peer_hd, &cfg));
        CHECK(memcmp(cfg.cie.vendor_info.vendor_id, HD_VID, 4) == 0);
        CHECK_EQ(cfg.cie.vendor_info.value_len, 5);
        CHECK(!codec_vendor_no_rtp_hdr(&cfg));
        CHECK(codec_for_mcc(&cfg) == &codec_aptx_hd_ops);
        CHECK(!codec_vendor_cfg_in_caps(aptx_local, &cfg));

        CHECK(!codec_vendor_select_cfg(aptx_local, &peer_hd, &cfg));
        CHECK(!codec_vendor_select_cfg(local, &peer_aptx, &cfg));
    }

    /* A local capability of the wrong length never matches. */
    {
        esp_a2d_mcc_t bad_local = hdn(0x22, 1), peer = hd5(0x22, 0, 0), cfg;
        CHECK(!codec_vendor_select_cfg(&bad_local, &peer, &cfg));
        CHECK(!codec_vendor_cfg_in_caps(&bad_local, &peer));
        CHECK(!codec_vendor_select_cfg(local, &peer, NULL));
    }

    /* cfg_in_caps: single-valued, inside local, exact length, reserved octets zero. */
    {
        struct { const char *what; esp_a2d_mcc_t cfg; bool ok; } t[] = {
            { "44.1 stereo",          hd5(0x22, 0, 0), true },
            { "48 stereo",            hd5(0x12, 0, 0), false },
            { "44.1 mono",            hd5(0x21, 0, 0), false },
            { "two rates",            hd5(0x32, 0, 0), false },
            { "two channel modes",    hd5(0x23, 0, 0), false },
            { "no channel mode",      hd5(0x20, 0, 0), false },
            { "reserved octet 1 set", hd5(0x22, 0x01, 0), false },
            { "reserved octet 4 set", hd5(0x22, 0, 0x80), false },
            { "one value octet",      hdn(0x22, 1), false },
            { "six value octets",     hdn(0x22, 6), false },
            { "classic aptX",         aptx(0x22), false },
            { "SBC",                  sbc_peer, false },
        };
        for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
            bool ok = codec_vendor_cfg_in_caps(local, &t[i].cfg);
            if (ok != t[i].ok) {
                fprintf(stderr, "HD cfg_in_caps(%s) = %d, expected %d\n", t[i].what, ok, t[i].ok);
                check_failures++;
            }
        }
    }

    /* open(): 44.1 or 48 kHz stereo with five value octets; another codec is an argument error. */
    {
        esp_a2d_mcc_t c48 = hd5(0x12, 0, 0), c32 = hd5(0x42, 0, 0), cmono = hd5(0x21, 0, 0), cshort = hdn(0x22, 1);
        esp_a2d_mcc_t a = aptx(0x22);
        codec_enc_t *enc = NULL;
        CHECK_EQ(codec_aptx_hd_ops.open(&c48, &enc), ESP_OK);
        codec_aptx_hd_ops.close(enc);
        enc = (codec_enc_t *)&enc;
        CHECK_EQ(codec_aptx_hd_ops.open(&c32, &enc), ESP_ERR_NOT_SUPPORTED);
        CHECK(enc == NULL);
        CHECK_EQ(codec_aptx_hd_ops.open(&cmono, &enc), ESP_ERR_NOT_SUPPORTED);
        CHECK_EQ(codec_aptx_hd_ops.open(&cshort, &enc), ESP_ERR_NOT_SUPPORTED);
        CHECK_EQ(codec_aptx_hd_ops.open(&a, &enc), ESP_ERR_INVALID_ARG);
        CHECK_EQ(codec_aptx_hd_ops.open(&sbc_peer, &enc), ESP_ERR_INVALID_ARG);
        CHECK_EQ(codec_aptx_hd_ops.open(NULL, &enc), ESP_ERR_INVALID_ARG);
        CHECK_EQ(codec_aptx_hd_ops.open(local, NULL), ESP_ERR_INVALID_ARG);
        CHECK_EQ(codec_aptx_ops.open(local, &enc), ESP_ERR_INVALID_ARG);
        codec_aptx_hd_ops.close(NULL);
    }

    /* 48 kHz HD: the speaker's 44.1 + 48 capability gives 48 kHz stereo. */
    {
        const esp_a2d_mcc_t *l48 = codec_aptx_hd_ops.local_caps_48k;
        const uint8_t want[5] = { 0x12, 0, 0, 0, 0 };
        CHECK(memcmp(l48->cie.vendor_info.value, want, 5) == 0);
        esp_a2d_mcc_t peer = hd5(0x32, 0, 0), cfg;
        CHECK(codec_vendor_select_cfg(l48, &peer, &cfg));
        CHECK(memcmp(cfg.cie.vendor_info.value, want, 5) == 0);
        CHECK(codec_vendor_cfg_in_caps(l48, &cfg));
        CHECK(!codec_vendor_cfg_in_caps(local, &cfg));
        peer = hd5(0x22, 0, 0);
        CHECK(!codec_vendor_select_cfg(l48, &peer, &cfg));
        CHECK(codec_aptx_hd_ops.encode_s24 != NULL);
    }

    /*
     * 24-bit input: encode_s24 equals aptx24_encode, and with samples that
     * are 16-bit values times 256 it equals the 16-bit encode.
     */
    {
        enum { FRAMES = 1000 };
        static int16_t p16[FRAMES * 2];
        static int32_t p24[FRAMES * 2], p16w[FRAMES * 2];
        static uint8_t a[FRAMES / 4 * 6], b[sizeof(a)], ref[sizeof(a)];
        uint32_t x = 777, consumed;
        uint16_t nf;
        codec_enc_t *enc = NULL;
        for (size_t i = 0; i < FRAMES * 2; i++) {
            x = x * 1103515245u + 12345u;
            p24[i] = (int32_t)(x << 8) >> 8;
            p16[i] = (int16_t)(x >> 16);
            p16w[i] = (int32_t)p16[i] * 256;
        }
        struct aptx_context *ctx = aptx_init(1);
        CHECK(ctx != NULL);
        CHECK_EQ(aptx24_encode(ctx, p24, FRAMES, ref, sizeof(ref)), sizeof(ref));
        aptx_finish(ctx);
        CHECK_EQ(codec_aptx_hd_ops.open(codec_aptx_hd_ops.local_caps_48k, &enc), ESP_OK);
        if (enc != NULL) {
            CHECK_EQ(codec_aptx_hd_ops.encode_s24(enc, p24, FRAMES, a, sizeof(a), &consumed, &nf), (int)sizeof(a));
            CHECK_EQ(consumed, FRAMES);
            CHECK_EQ(nf, FRAMES / 4);
            CHECK(memcmp(a, ref, sizeof(a)) == 0);
            codec_aptx_hd_ops.reset(enc);
            CHECK_EQ(codec_aptx_hd_ops.encode_s24(enc, p16w, FRAMES, a, sizeof(a), &consumed, &nf), (int)sizeof(a));
            codec_aptx_hd_ops.reset(enc);
            CHECK_EQ(codec_aptx_hd_ops.encode(enc, p16, FRAMES, b, sizeof(b), &consumed, &nf), (int)sizeof(b));
            CHECK(memcmp(a, b, sizeof(a)) == 0);
            codec_aptx_hd_ops.close(enc);
        }
    }

    /*
     * Encoder: output equals aptx16 with an aptX HD context; reset restarts
     * the stream (same bytes as a fresh encoder); whole codewords only, and
     * a short output buffer limits the codewords encoded.
     */
    {
        enum { FRAMES = 1000 };
        static int16_t pcm[FRAMES * 2];
        static uint8_t a[FRAMES / 4 * 6], b[sizeof(a)], ref[sizeof(a)];
        uint32_t x = 12345, consumed;
        uint16_t nf;
        codec_enc_t *enc = NULL;

        for (size_t i = 0; i < FRAMES * 2; i++) {
            x = x * 1103515245u + 12345u;
            pcm[i] = (int16_t)(x >> 16);
        }
        struct aptx_context *ctx = aptx_init(1);
        CHECK(ctx != NULL);
        CHECK_EQ(aptx16_encode(ctx, pcm, FRAMES, ref, sizeof(ref)), sizeof(ref));
        aptx_finish(ctx);

        CHECK_EQ(codec_aptx_hd_ops.open(local, &enc), ESP_OK);
        if (enc == NULL) {
            return;
        }
        CHECK_EQ(codec_aptx_hd_ops.encode(enc, pcm, FRAMES, a, sizeof(a), &consumed, &nf), (int)sizeof(a));
        CHECK_EQ(consumed, FRAMES);
        CHECK_EQ(nf, FRAMES / 4);
        CHECK(memcmp(a, ref, sizeof(a)) == 0);

        /* After reset the same input gives the same bytes again. */
        codec_aptx_hd_ops.reset(enc);
        CHECK_EQ(codec_aptx_hd_ops.encode(enc, pcm, FRAMES, b, sizeof(b), &consumed, &nf), (int)sizeof(b));
        CHECK(memcmp(b, ref, sizeof(b)) == 0);

        /* Without reset the encoder state continues: the bytes differ. */
        CHECK_EQ(codec_aptx_hd_ops.encode(enc, pcm, FRAMES, b, sizeof(b), &consumed, &nf), (int)sizeof(b));
        CHECK(memcmp(b, ref, sizeof(b)) != 0);

        /* A remainder of 1..3 frames and a short buffer: whole codewords only. */
        codec_aptx_hd_ops.reset(enc);
        CHECK_EQ(codec_aptx_hd_ops.encode(enc, pcm, 7, b, sizeof(b), &consumed, &nf), 6);
        CHECK_EQ(consumed, 4);
        CHECK_EQ(nf, 1);
        CHECK_EQ(codec_aptx_hd_ops.encode(enc, pcm + 8, FRAMES - 4, b + 6, 17, &consumed, &nf), 12);
        CHECK_EQ(consumed, 8);
        CHECK_EQ(nf, 2);
        CHECK(memcmp(b, ref, 18) == 0);
        CHECK_EQ(codec_aptx_hd_ops.encode(enc, pcm, 3, b, sizeof(b), &consumed, &nf), 0);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(nf, 0);

        codec_aptx_hd_ops.close(enc);
    }
}
#endif
