/*
 * codec: A2DP source encoders behind one small interface.
 *
 * The A2DP stream task stays codec-agnostic: it picks the back end from the
 * negotiated configuration (ESP_A2D_AUDIO_CFG_EVT), asks it for a packet
 * plan, and then, for every packet, takes the next frame count and deadline
 * increment from the plan, pulls that many PCM frames, encodes them and
 * hands the result to esp_a2d_source_audio_data_send().
 *
 * PCM: interleaved stereo (L R L R ...) at 44100 or 48000 Hz. A "frame" is
 * one stereo sample pair. Samples are either signed 16-bit (encode()) or
 * 24-bit values in 32-bit integers, sign-extended, range -2^23 .. 2^23 - 1
 * (encode_s24(), only back ends whose codec carries more than 16 bits: aptX
 * HD). The pipeline runs at one rate at a time, chosen by the application;
 * each back end has one endpoint capability per rate (codec_local_caps()),
 * the application registers the one of its rate, and configurations at any
 * other rate or in mono are refused.
 *
 * Back ends:
 *
 *   codec_aptx_ops  classic aptX (vendor codec, libfreeaptx). Endpoint
 *                   capability: one rate, stereo (value octet 0x22 at
 *                   44.1 kHz, 0x12 at 48 kHz). 16-bit input.
 *   codec_aptx_hd_ops
 *                   aptX HD (vendor codec, libfreeaptx), only with
 *                   CODEC_APTX_HD_ENABLED. Endpoint capability: one rate,
 *                   stereo (value octets 22 00 00 00 00 or 12 00 00 00 00).
 *                   16- or 24-bit input; 24-bit samples reach the encoder
 *                   unchanged.
 *   codec_sbc_ops   SBC (espressif/esp_audio_codec). Endpoint capability:
 *                   one rate, joint stereo or stereo, 16 blocks, 8 subbands,
 *                   loudness allocation, bitpool 2..53. 16-bit input.
 *
 * Register the preferred codec on the lowest SEID (the stack takes the lowest
 * matching SEID when the ESP32 initiates): aptX HD, then aptX, then SBC.
 * Register codec_vendor_ops with esp_a2d_source_register_vendor_codec_ops();
 * the one set of operations serves every vendor endpoint.
 *
 * ---------------------------------------------------------------------------
 * Contract with Bluedroid (ESP-IDF master, external codec mode), per packet:
 *
 *   buf = esp_a2d_audio_buff_alloc(max_payload);
 *       The stack reserves its own headroom in front of buf->data: for SBC
 *       one extra octet for the SBC media payload header, for a vendor codec
 *       none (btc_av.c, btc_av_audio_buff_alloc()). The layout follows the
 *       codec of the configured stream, so allocate only after
 *       ESP_A2D_AUDIO_CFG_EVT; before it the call returns NULL.
 *   n = ops->encode(enc, pcm, frames, buf->data, buf->buff_size,
 *                   &consumed, &number_frame);
 *   buf->data_len     = n;            encoded payload only
 *   buf->number_frame = number_frame;
 *       SBC: number of SBC frames in data (1..15). The stack copies it into
 *       BT_HDR.layer_specific (btc_av.c, btc_a2d_src_audio_data_send()) and
 *       bta_av_co_audio_src_data_path() (bta_av_co.c) writes the 1-octet
 *       SBC payload header from it through bta_av_sbc_bld_hdr()
 *       (bta_av_sbc.c), which keeps 4 bits: hence at most 15 frames.
 *       aptX, aptX HD: ignored by the stack (vendor payloads go out as they
 *       are); the back end reports the codeword count.
 *   buf->timestamp    = rtp_ts;  rtp_ts += consumed;
 *       Goes into the RTP header (bta_av_data_path() -> AVDT_WriteReqOpt()).
 *       Counted in PCM frames, like the stack's own SBC encoder did
 *       (btc_a2dp_source.c: += frames * blocks * subbands). The same holds
 *       for aptX HD: the timestamp counts PCM frames at the stream's rate, as other
 *       aptX HD sources send it. The stack fills the rest of the RTP header
 *       itself (payload type 96 for a vendor codec, sequence number counted
 *       per packet from the stream's open, SSRC). Without an RTP header
 *       (classic aptX, uses_rtp_header == false) the timestamp is not sent.
 *       Keep one rtp_ts per stream (start it anywhere, e.g. 0, when the
 *       stream starts) and let it wrap modulo 2^32.
 *   esp_a2d_source_audio_data_send(conn, buf);
 *       ESP_OK: the stack owns and frees buf. Anything else: buf is still
 *       the caller's. ESP_FAIL means the 27-entry queue was full
 *       (btc_a2dp_source_ext_codec.c); count it, drop the packet, never
 *       stretch the schedule.
 *
 * Payload size limit (esp_a2d_source_audio_data_send() rejects larger ones
 * with ESP_ERR_INVALID_SIZE): with audio_mtu from ESP_A2D_CONNECTION_STATE_EVT
 * (the L2CAP MTU minus the 12-octet RTP header minus 1, btc_av.c BTA_AV_OPEN_EVT)
 *   SBC:     data_len <= audio_mtu       (the stack adds the 1-octet header)
 *   aptX:    data_len <= audio_mtu + 13  (no RTP header, no SBC header octet)
 *   aptX HD: data_len <= audio_mtu + 1   (RTP header, no SBC header octet)
 * codec_payload_max() does this sum (btc_av.c, btc_av_vendor_payload_max()).
 * SCMS-T is not enabled in this project; with it the vendor limit would
 * shrink by one, and classic aptX would also carry the RTP header.
 * ---------------------------------------------------------------------------
 *
 * Pacing: external codec mode sends every packet at once, so the stream
 * task alone keeps time. A schedule whose long-run rate is off by any amount
 * makes the speaker's jitter buffer drain or overflow, heard as periodic
 * dropouts. codec_plan_next() returns the PCM frame count of the next packet
 * and the deadline increment in microseconds; the increments carry their
 * rounding remainder forward, so after any number of packets the sum of the
 * increments equals floor(frames_sent * 1e6 / rate) exactly. Keep absolute
 * deadlines (deadline += increment), never "now + increment".
 */

#ifndef CODEC_H
#define CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_a2dp_api.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * aptX HD support (Kconfig CODEC_APTX_HD). 0: codec_aptx_hd_ops does not
 * exist and the vendor operations refuse aptX HD like any other unknown
 * vendor codec.
 */
#ifdef CONFIG_CODEC_APTX_HD
#define CODEC_APTX_HD_ENABLED  1
#else
#define CODEC_APTX_HD_ENABLED  0
#endif

/* Sampling rates the pipeline runs at. */
#define CODEC_RATE_44K         44100u
#define CODEC_RATE_48K         48000u
#define CODEC_CHANNELS         2u
#define CODEC_PLAN_PATTERN_MAX 8u

/* Encoder instance; owned by the back end that opened it. */
typedef struct codec_enc codec_enc_t;

/*
 * Packet plan: a cyclic pattern of PCM frame counts per packet plus the
 * pacing state. Filled by ops->packet_plan(), consumed by codec_plan_next().
 */
typedef struct {
    uint16_t pattern[CODEC_PLAN_PATTERN_MAX]; /* PCM frames per packet, cyclic */
    uint8_t  len;                             /* entries used in pattern */
    uint8_t  pos;                             /* next entry */
    uint16_t max_frames;                      /* largest pattern entry: size the PCM buffer */
    uint16_t max_payload;                     /* largest encoded payload in octets: size the send buffer */
    uint32_t rate_hz;                         /* PCM frames per second */
    uint32_t us_rem;                          /* carried remainder, in units of 1/rate_hz us */
} codec_plan_t;

typedef struct codec_ops {
    const char *name;

    /*
     * Capability to register with esp_a2d_source_register_stream_endpoint(),
     * at 44.1 kHz and at 48 kHz (codec_local_caps() picks by rate).
     */
    const esp_a2d_mcc_t *local_caps;
    const esp_a2d_mcc_t *local_caps_48k;

    /*
     * Whether packets carry the 12-octet RTP header, and with it the
     * timestamp from buf->timestamp (SBC, aptX HD; see the file comment).
     */
    bool uses_rtp_header;

    /* Octets a payload may exceed audio_mtu by; use codec_payload_max(). */
    uint16_t audio_mtu_extra;

    /*
     * Open an encoder for the negotiated configuration (the mcc of
     * ESP_A2D_AUDIO_CFG_EVT). Allocates (aptX and aptX HD: about 4.4 KB
     * internal RAM).
     * ESP_ERR_NOT_SUPPORTED: a configuration this pipeline cannot produce;
     * ESP_ERR_NO_MEM; ESP_ERR_INVALID_ARG: not this back end's codec.
     */
    esp_err_t (*open)(const esp_a2d_mcc_t *cfg, codec_enc_t **enc);

    /*
     * Fill *plan for packets of at most payload_max octets
     * (codec_payload_max()). ESP_ERR_INVALID_SIZE if not even one codec unit
     * fits.
     */
    esp_err_t (*packet_plan)(const codec_enc_t *enc, uint16_t payload_max, codec_plan_t *plan);

    /*
     * Encode up to `frames` PCM frames into out. Only whole codec units are
     * encoded (aptX, aptX HD: 4 frames; SBC: blocks * subbands frames, at most 15 SBC
     * frames per call), limited by out_cap. Feed exactly the plan's frame
     * count and a buffer of at least plan.max_payload octets and everything
     * is consumed. *frames_consumed: PCM frames used; *number_frame: value
     * for esp_a2d_audio_buff_t.number_frame. Returns octets written, or -1 on
     * an encoder error. No allocation, no logging.
     */
    int (*encode)(codec_enc_t *enc, const int16_t *pcm, uint32_t frames,
                  uint8_t *out, size_t out_cap,
                  uint32_t *frames_consumed, uint16_t *number_frame);

    /*
     * As encode(), for 24-bit samples in 32-bit integers (see the file
     * comment). NULL for a codec that carries 16 bits only: reduce the
     * samples with codec_pcm_s24_to_s16() and use encode().
     */
    int (*encode_s24)(codec_enc_t *enc, const int32_t *pcm, uint32_t frames,
                      uint8_t *out, size_t out_cap,
                      uint32_t *frames_consumed, uint16_t *number_frame);

    /* Start of a new stream: clear the encoder state without reallocating. */
    void (*reset)(codec_enc_t *enc);

    void (*close)(codec_enc_t *enc);
} codec_ops_t;

extern const codec_ops_t codec_aptx_ops;
extern const codec_ops_t codec_sbc_ops;
#if CODEC_APTX_HD_ENABLED
extern const codec_ops_t codec_aptx_hd_ops;

/*
 * aptX HD packet size in octets for encoders opened from now on (rounded
 * down to whole codewords, capped by the link's payload limit). 0 restores
 * the default, CODEC_APTX_HD_PKT. Returns the value in force.
 */
uint16_t codec_aptx_hd_set_packet_octets(uint16_t octets);
uint16_t codec_aptx_hd_packet_octets(void);
#endif

/* ops' endpoint capability at rate_hz (CODEC_RATE_44K or _48K), else NULL. */
static inline const esp_a2d_mcc_t *codec_local_caps(const codec_ops_t *ops, uint32_t rate_hz)
{
    return rate_hz == CODEC_RATE_48K ? ops->local_caps_48k : rate_hz == CODEC_RATE_44K ? ops->local_caps : NULL;
}

/*
 * Sampling rate of a single-valued configuration of one of the back ends
 * (SBC, aptX, aptX HD): 44100 or 48000, 0 for anything else.
 */
uint32_t codec_cfg_rate(const esp_a2d_mcc_t *cfg);

/*
 * Reduce `samples` 24-bit samples (in 32-bit integers) to 16 bits in place:
 * the result is an int16_t array at the start of the same buffer. Rounded
 * to the nearest 16-bit value (halves away from minus infinity: add 2^7,
 * shift right by 8) and saturated at +32767; no dither, so the reduction
 * error is the plain rounding error, below the 16-bit noise floor of SBC
 * and classic aptX.
 */
void codec_pcm_s24_to_s16(void *buf, size_t samples);

/*
 * Back end for a configuration or capability, by codec type and, for vendor
 * codecs, vendor and codec ID. NULL if none. Does not check the
 * configuration's parameters; ops->open() does.
 */
const codec_ops_t *codec_for_mcc(const esp_a2d_mcc_t *mcc);

/* Largest payload esp_a2d_source_audio_data_send() accepts for this codec. */
static inline uint16_t codec_payload_max(const codec_ops_t *ops, uint16_t audio_mtu)
{
    uint32_t m = (uint32_t)audio_mtu + ops->audio_mtu_extra;
    return (uint16_t)(m > UINT16_MAX ? UINT16_MAX : m);
}

/*
 * Next packet: returns its PCM frame count and sets *deadline_inc_us to the
 * time that packet covers. Exact in the long run (see the file comment).
 */
uint32_t codec_plan_next(codec_plan_t *plan, uint32_t *deadline_inc_us);

/* Restart the pattern and drop the carried remainder (new stream). */
void codec_plan_restart(codec_plan_t *plan);

/*
 * Vendor codec operations for esp_a2d_source_register_vendor_codec_ops().
 * They run in the Bluetooth stack task: quick, stateless, re-entrant. They
 * dispatch on vendor ID and codec ID: classic aptX and, with
 * CODEC_APTX_HD_ENABLED, aptX HD are accepted; any other vendor or codec ID
 * (LDAC, aptX HD when it is compiled out, ...) is refused, so the stack
 * falls back to another endpoint. Local capability, peer capability and
 * configuration must all be the same codec.
 *
 *   select_cfg   stereo at the local capability's rate if the peer has
 *                both (the local capability has one rate; with both, 48 kHz
 *                wins); anything else is refused (no mono).
 *                aptX HD: the peer capability must have exactly the 5 value
 *                octets of aptX HD; the configuration written is
 *                22 00 00 00 00 or 12 00 00 00 00 (reserved octets zero).
 *   cfg_in_caps  true for a single-valued configuration inside local with
 *                the codec's exact value length (aptX 1, aptX HD 5; the
 *                aptX HD reserved octets zero).
 *   no_rtp_hdr   true for classic aptX, false for aptX HD (it carries the
 *                RTP header) and everything else.
 */
bool codec_vendor_select_cfg(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *peer_caps,
                             esp_a2d_mcc_t *cfg);
bool codec_vendor_cfg_in_caps(const esp_a2d_mcc_t *local_caps, const esp_a2d_mcc_t *cfg);
bool codec_vendor_no_rtp_hdr(const esp_a2d_mcc_t *cfg);

extern const esp_a2d_vendor_codec_ops_t codec_vendor_ops;

#ifdef __cplusplus
}
#endif

#endif /* CODEC_H */
