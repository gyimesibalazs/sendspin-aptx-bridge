/*
 * aptX and aptX HD back ends (libfreeaptx through aptx16) and the vendor
 * codec operations for the Bluetooth stack. Both variants share this code;
 * they differ in identifiers, value length, codeword size, RTP header and
 * packet plan, which a variant descriptor carries.
 *
 * Classic aptX: packets carry whole codewords (4 PCM frames, 4 octets), no
 * RTP header, no payload header. Pacing follows the Android reference
 * encoder. At 44.1 kHz: one packet per nominal 15 ms, seven of 660 octets
 * then one of 672, which is 5292 frames per 120 ms, exactly 44100 frames/s.
 * At 48 kHz: 672 octets every 14 ms, exactly 48000 frames/s. Each packet
 * fits one 2-DH5 baseband packet.
 *
 * aptX HD: packets carry the RTP header (written by the stack) and whole
 * codewords (4 PCM frames, 6 octets), no payload header. Every packet is
 * CODEC_APTX_HD_PKT octets (440 frames, a nominal 9.98 ms at 44.1 kHz and
 * 9.17 ms at 48 kHz; the packet size depends on the baseband packet, not
 * on the rate), the largest
 * whole-codeword payload that fits one 2-DH5 baseband packet together with
 * the L2CAP and RTP headers. The Android reference sends 594 to 648 octets
 * every 9 ms; any packet size within one baseband packet is equivalent for
 * the sink, and fewer, fuller packets take fewer baseband slots on a radio
 * that Wi-Fi shares.
 *
 * For both, when the link's payload limit is below the reference size the
 * packets are the largest whole-codeword size that fits, sent more often.
 * The pacer derives the deadlines from the frame counts, so the long-run
 * rate is exact whatever the pattern.
 */

#include <stdlib.h>
#include <string.h>

#include "aptx16.h"
#include "codec_priv.h"

typedef struct {
    uint8_t vendor_id[4];
    uint8_t codec_id[2];
    uint8_t value_len;             /* exact value length of caps and configurations */
    uint8_t hd;                    /* aptx_init() argument */
    uint8_t codeword_bytes;
    const esp_a2d_mcc_t *caps;     /* local capability = the only configuration we use */
} aptx_variant_t;

struct codec_enc {
    struct aptx_context *ctx;
    const aptx_variant_t *v;
    uint32_t rate_hz;
};

static const esp_a2d_mcc_t s_aptx_caps = {
    .type = ESP_A2D_MCT_NON_A2DP,
    .cie.vendor_info = {
        .vendor_id = CODEC_APTX_VENDOR_ID,
        .codec_id = CODEC_APTX_CODEC_ID,
        .value_len = CODEC_APTX_VALUE_LEN,
        .value = { CODEC_APTX_SF_44100 | CODEC_APTX_CH_STEREO },
    },
};

static const esp_a2d_mcc_t s_aptx_caps_48k = {
    .type = ESP_A2D_MCT_NON_A2DP,
    .cie.vendor_info = {
        .vendor_id = CODEC_APTX_VENDOR_ID,
        .codec_id = CODEC_APTX_CODEC_ID,
        .value_len = CODEC_APTX_VALUE_LEN,
        .value = { CODEC_APTX_SF_48000 | CODEC_APTX_CH_STEREO },
    },
};

static const aptx_variant_t s_aptx = {
    .vendor_id = CODEC_APTX_VENDOR_ID,
    .codec_id = CODEC_APTX_CODEC_ID,
    .value_len = CODEC_APTX_VALUE_LEN,
    .hd = 0,
    .codeword_bytes = APTX16_CODEWORD_BYTES,
    .caps = &s_aptx_caps,
};

#if CODEC_APTX_HD_ENABLED
static const esp_a2d_mcc_t s_aptx_hd_caps = {
    .type = ESP_A2D_MCT_NON_A2DP,
    .cie.vendor_info = {
        .vendor_id = CODEC_APTX_HD_VENDOR_ID,
        .codec_id = CODEC_APTX_HD_CODEC_ID,
        .value_len = CODEC_APTX_HD_VALUE_LEN,
        /* rate and channel mode as for aptX, then four reserved octets */
        .value = { CODEC_APTX_SF_44100 | CODEC_APTX_CH_STEREO, 0, 0, 0, 0 },
    },
};

static const esp_a2d_mcc_t s_aptx_hd_caps_48k = {
    .type = ESP_A2D_MCT_NON_A2DP,
    .cie.vendor_info = {
        .vendor_id = CODEC_APTX_HD_VENDOR_ID,
        .codec_id = CODEC_APTX_HD_CODEC_ID,
        .value_len = CODEC_APTX_HD_VALUE_LEN,
        .value = { CODEC_APTX_SF_48000 | CODEC_APTX_CH_STEREO, 0, 0, 0, 0 },
    },
};

static const aptx_variant_t s_aptx_hd = {
    .vendor_id = CODEC_APTX_HD_VENDOR_ID,
    .codec_id = CODEC_APTX_HD_CODEC_ID,
    .value_len = CODEC_APTX_HD_VALUE_LEN,
    .hd = 1,
    .codeword_bytes = APTX16_HD_CODEWORD_BYTES,
    .caps = &s_aptx_hd_caps,
};
#endif

/* Vendor ID and codec ID of v, and a value length the stack can store. */
static bool is_variant(const aptx_variant_t *v, const esp_a2d_mcc_t *mcc)
{
    return mcc != NULL && mcc->type == ESP_A2D_MCT_NON_A2DP &&
           memcmp(mcc->cie.vendor_info.vendor_id, v->vendor_id, sizeof(v->vendor_id)) == 0 &&
           memcmp(mcc->cie.vendor_info.codec_id, v->codec_id, sizeof(v->codec_id)) == 0 &&
           mcc->cie.vendor_info.value_len >= 1 &&
           mcc->cie.vendor_info.value_len <= CONFIG_BT_A2DP_CODEC_VENDOR_VALUE_LEN_MAX;
}

bool codec_aptx_is_aptx(const esp_a2d_mcc_t *mcc)
{
    return is_variant(&s_aptx, mcc);
}

#if CODEC_APTX_HD_ENABLED
bool codec_aptx_hd_is_aptx_hd(const esp_a2d_mcc_t *mcc)
{
    return is_variant(&s_aptx_hd, mcc);
}
#endif

/* The variant mcc belongs to, or NULL. */
static const aptx_variant_t *variant_of(const esp_a2d_mcc_t *mcc)
{
    if (is_variant(&s_aptx, mcc)) {
        return &s_aptx;
    }
#if CODEC_APTX_HD_ENABLED
    if (is_variant(&s_aptx_hd, mcc)) {
        return &s_aptx_hd;
    }
#endif
    return NULL;
}

/* Exactly one bit set. */
static bool single_bit(uint8_t v)
{
    return v != 0 && (v & (v - 1)) == 0;
}

/* --- vendor codec operations (Bluetooth stack task) ------------------------- */

bool codec_vendor_select_cfg(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *peer_caps,
                             esp_a2d_mcc_t *cfg)
{
    const aptx_variant_t *v = variant_of(local_caps);

    if (cfg == NULL || v == NULL || !is_variant(v, peer_caps)) {
        return false;
    }
    /*
     * Classic aptX has a single value octet and tolerates a peer that sends
     * more (only the first is read). aptX HD has a fixed length; anything
     * else is not a well-formed aptX HD capability.
     */
    if (v->hd && (local_caps->cie.vendor_info.value_len != v->value_len ||
                  peer_caps->cie.vendor_info.value_len != v->value_len)) {
        return false;
    }
    uint8_t common = local_caps->cie.vendor_info.value[0] & peer_caps->cie.vendor_info.value[0];
    uint8_t sf = (common & CODEC_APTX_SF_48000) ? CODEC_APTX_SF_48000
               : (common & CODEC_APTX_SF_44100) ? CODEC_APTX_SF_44100 : 0;
    if (sf == 0 || !(common & CODEC_APTX_CH_STEREO)) {
        return false;
    }
    *cfg = *v->caps;
    cfg->cie.vendor_info.value[0] = (uint8_t)(sf | CODEC_APTX_CH_STEREO);
    return true;
}

bool codec_vendor_cfg_in_caps(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *cfg)
{
    const aptx_variant_t *v = variant_of(local_caps);

    if (v == NULL || !is_variant(v, cfg) || cfg->cie.vendor_info.value_len != v->value_len ||
        local_caps->cie.vendor_info.value_len != v->value_len) {
        return false;
    }
    uint8_t f = cfg->cie.vendor_info.value[0];
    if (!single_bit(f & CODEC_APTX_SF_MASK) || !single_bit(f & CODEC_APTX_CH_MASK)) {
        return false;
    }
    /* No bit the local capability lacks; for aptX HD that keeps the reserved octets zero. */
    for (unsigned i = 0; i < v->value_len; i++) {
        if (cfg->cie.vendor_info.value[i] & ~local_caps->cie.vendor_info.value[i]) {
            return false;
        }
    }
    return true;
}

bool codec_vendor_no_rtp_hdr(const esp_a2d_mcc_t *cfg)
{
    /* Classic aptX goes without the RTP header; aptX HD carries it. */
    return codec_aptx_is_aptx(cfg);
}

const esp_a2d_vendor_codec_ops_t codec_vendor_ops = {
    .select_cfg = codec_vendor_select_cfg,
    .cfg_in_caps = codec_vendor_cfg_in_caps,
    .no_rtp_hdr = codec_vendor_no_rtp_hdr,
};

/* --- encoder ---------------------------------------------------------------- */

static esp_err_t aptx_open_variant(const aptx_variant_t *v, const esp_a2d_mcc_t *cfg, codec_enc_t **out)
{
    if (out == NULL || !is_variant(v, cfg)) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    uint8_t f = cfg->cie.vendor_info.value[0];
    if ((f != (CODEC_APTX_SF_44100 | CODEC_APTX_CH_STEREO) && f != (CODEC_APTX_SF_48000 | CODEC_APTX_CH_STEREO)) ||
        (v->hd && cfg->cie.vendor_info.value_len != v->value_len)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    codec_enc_t *enc = calloc(1, sizeof(*enc));
    if (enc == NULL) {
        return ESP_ERR_NO_MEM;
    }
    enc->v = v;
    enc->rate_hz = codec_cfg_rate(cfg);
    enc->ctx = aptx_init(v->hd);
    if (enc->ctx == NULL) {
        free(enc);
        return ESP_ERR_NO_MEM;
    }
    *out = enc;
    return ESP_OK;
}

static esp_err_t be_aptx_open(const esp_a2d_mcc_t *cfg, codec_enc_t **out)
{
    return aptx_open_variant(&s_aptx, cfg, out);
}

#if CODEC_APTX_HD_ENABLED
static volatile uint16_t s_hd_pkt = CODEC_APTX_HD_PKT;

uint16_t codec_aptx_hd_set_packet_octets(uint16_t octets)
{
    uint16_t v = (uint16_t)(octets - octets % APTX16_HD_CODEWORD_BYTES);
    s_hd_pkt = v >= APTX16_HD_CODEWORD_BYTES ? v : CODEC_APTX_HD_PKT;
    return s_hd_pkt;
}

uint16_t codec_aptx_hd_packet_octets(void)
{
    return s_hd_pkt;
}
#endif

static esp_err_t be_aptx_packet_plan(const codec_enc_t *enc, uint16_t payload_max, codec_plan_t *plan)
{
    const unsigned cw = enc->v->codeword_bytes;
    uint16_t cap = (uint16_t)(payload_max - payload_max % cw);

    if (cap < cw) {
        return ESP_ERR_INVALID_SIZE;
    }
    memset(plan, 0, sizeof(*plan));
    plan->rate_hz = enc->rate_hz;
    if (!enc->v->hd && enc->rate_hz == CODEC_RATE_48K && cap >= CODEC_APTX_PKT_48K) {
        plan->pattern[0] = CODEC_APTX_PKT_48K;
        plan->len = 1;
        plan->max_payload = CODEC_APTX_PKT_48K;
    } else if (!enc->v->hd && cap >= CODEC_APTX_PKT_LONG) {
        for (unsigned i = 0; i < CODEC_APTX_PKT_PATTERN - 1; i++) {
            plan->pattern[i] = CODEC_APTX_PKT_SHORT;
        }
        plan->pattern[CODEC_APTX_PKT_PATTERN - 1] = CODEC_APTX_PKT_LONG;
        plan->len = CODEC_APTX_PKT_PATTERN;
        plan->max_payload = CODEC_APTX_PKT_LONG;
#if CODEC_APTX_HD_ENABLED
    } else if (enc->v->hd && cap >= s_hd_pkt) {
        plan->pattern[0] = (uint16_t)(s_hd_pkt / cw * APTX16_FRAMES_PER_CODEWORD);
        plan->len = 1;
        plan->max_payload = s_hd_pkt;
#endif
    } else {
        plan->pattern[0] = (uint16_t)(cap / cw * APTX16_FRAMES_PER_CODEWORD);
        plan->len = 1;
        plan->max_payload = cap;
    }
    /* Every entry is a whole number of codewords; the largest is the last or only one. */
    plan->max_frames = (uint16_t)(plan->max_payload / cw * APTX16_FRAMES_PER_CODEWORD);
    return ESP_OK;
}

static int be_aptx_encode(codec_enc_t *enc, const int16_t *pcm, uint32_t frames,
                          uint8_t *out, size_t out_cap,
                          uint32_t *frames_consumed, uint16_t *number_frame)
{
    /*
     * aptX HD takes 24-bit samples; aptx16 feeds each 16-bit sample as
     * sample * 2^8, which is how any source plays 16-bit material over
     * aptX HD. The codec's own quantisation noise is still lower than with
     * classic aptX; nothing is dithered or resampled here.
     */
    size_t n = aptx16_encode(enc->ctx, pcm, frames, out, out_cap);
    size_t codewords = n / enc->v->codeword_bytes;

    *frames_consumed = (uint32_t)(codewords * APTX16_FRAMES_PER_CODEWORD);
    *number_frame = (uint16_t)codewords;
    return (int)n;
}

#if CODEC_APTX_HD_ENABLED
/* aptX HD with 24-bit input: the samples reach the encoder unchanged. */
static int be_aptx_encode_s24(codec_enc_t *enc, const int32_t *pcm, uint32_t frames,
                              uint8_t *out, size_t out_cap,
                              uint32_t *frames_consumed, uint16_t *number_frame)
{
    size_t n = aptx24_encode(enc->ctx, pcm, frames, out, out_cap);
    size_t codewords = n / enc->v->codeword_bytes;

    *frames_consumed = (uint32_t)(codewords * APTX16_FRAMES_PER_CODEWORD);
    *number_frame = (uint16_t)codewords;
    return (int)n;
}
#endif

static void be_aptx_reset(codec_enc_t *enc)
{
    aptx_reset(enc->ctx);
}

static void be_aptx_close(codec_enc_t *enc)
{
    if (enc != NULL) {
        aptx_finish(enc->ctx);
        free(enc);
    }
}

const codec_ops_t codec_aptx_ops = {
    .name = "aptX",
    .local_caps = &s_aptx_caps,
    .local_caps_48k = &s_aptx_caps_48k,
    .uses_rtp_header = false,
    /* the SBC header octet and the RTP header the stream goes without */
    .audio_mtu_extra = 1 + 12,
    .open = be_aptx_open,
    .packet_plan = be_aptx_packet_plan,
    .encode = be_aptx_encode,
    .encode_s24 = NULL,  /* classic aptX carries 16 bits: the caller reduces */
    .reset = be_aptx_reset,
    .close = be_aptx_close,
};

#if CODEC_APTX_HD_ENABLED
static esp_err_t be_aptx_hd_open(const esp_a2d_mcc_t *cfg, codec_enc_t **out)
{
    return aptx_open_variant(&s_aptx_hd, cfg, out);
}

const codec_ops_t codec_aptx_hd_ops = {
    .name = "aptX HD",
    .local_caps = &s_aptx_hd_caps,
    .local_caps_48k = &s_aptx_hd_caps_48k,
    .uses_rtp_header = true,
    /* the SBC header octet; the RTP header is sent */
    .audio_mtu_extra = 1,
    .open = be_aptx_hd_open,
    .packet_plan = be_aptx_packet_plan,
    .encode = be_aptx_encode,
    .encode_s24 = be_aptx_encode_s24,
    .reset = be_aptx_reset,
    .close = be_aptx_close,
};
#endif
