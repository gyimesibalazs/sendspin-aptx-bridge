/*
 * SBC encoder binding to espressif/esp_audio_codec.
 *
 * esp_sbc_enc_open() makes one heap allocation for the encoder state;
 * esp_sbc_enc_process() encodes as many whole SBC frames as the input holds
 * (input length a multiple of blocks * subbands * 2 channels * 2 octets) and
 * needs no alignment of the input or output buffer.
 */

#include "esp_sbc_enc.h"

#include "codec_priv.h"

esp_err_t codec_sbc_lib_open(const codec_sbc_params_t *p, void **lib)
{
    esp_sbc_enc_config_t cfg = ESP_SBC_STD_ENC_CONFIG_DEFAULT();

    cfg.allocation_method = p->loudness ? ESP_SBC_ALLOC_LOUDNESS : ESP_SBC_ALLOC_SNR;
    switch (p->ch_mode) {
    case ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL: cfg.ch_mode = ESP_SBC_CH_MODE_DUAL; break;
    case ESP_A2D_SBC_CIE_CH_MODE_STEREO:       cfg.ch_mode = ESP_SBC_CH_MODE_STEREO; break;
    case ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO: cfg.ch_mode = ESP_SBC_CH_MODE_JOINT_STEREO; break;
    default: return ESP_ERR_NOT_SUPPORTED;
    }
    cfg.sample_rate = (int)p->rate_hz;
    cfg.bits_per_sample = 16;
    cfg.bitpool = p->bitpool;
    cfg.block_length = p->blocks;
    cfg.sub_bands_num = p->subbands;

    void *h = NULL;
    esp_audio_err_t ret = esp_sbc_enc_open(&cfg, sizeof(cfg), &h);
    if (ret == ESP_AUDIO_ERR_MEM_LACK) {
        return ESP_ERR_NO_MEM;
    }
    if (ret != ESP_AUDIO_ERR_OK || h == NULL) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    /*
     * The packet plan and the stack's frame count rely on the library
     * taking whole stereo frames of PCM and producing exactly the frame
     * length of the A2DP formula; refuse the configuration otherwise rather
     * than send packets the speaker cannot parse.
     */
    int in_size = 0, out_size = 0;
    if (esp_sbc_enc_get_frame_size(h, &in_size, &out_size) != ESP_AUDIO_ERR_OK ||
        in_size != p->frame_samples * p->channels * (int)sizeof(int16_t) ||
        out_size < p->frame_len) {
        esp_sbc_enc_close(h);
        return ESP_ERR_NOT_SUPPORTED;
    }
    *lib = h;
    return ESP_OK;
}

int codec_sbc_lib_encode(void *lib, const codec_sbc_params_t *p, const int16_t *pcm,
                         uint32_t n_frames, uint8_t *out, size_t out_cap)
{
    esp_audio_enc_in_frame_t in = {
        /* the library does not write to its input */
        .buffer = (uint8_t *)(uintptr_t)pcm,
        .len = n_frames * p->frame_samples * p->channels * (uint32_t)sizeof(int16_t),
    };
    esp_audio_enc_out_frame_t outf = {
        .buffer = out,
        .len = (uint32_t)out_cap,
    };
    if (esp_sbc_enc_process(lib, &in, &outf) != ESP_AUDIO_ERR_OK) {
        return -1;
    }
    return (int)outf.encoded_bytes;
}

void codec_sbc_lib_reset(void *lib)
{
    esp_sbc_enc_reset(lib);
}

void codec_sbc_lib_close(void *lib)
{
    if (lib != NULL) {
        esp_sbc_enc_close(lib);
    }
}
