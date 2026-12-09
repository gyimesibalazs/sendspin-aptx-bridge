/*
 * Host stand-in for the SBC encoder library binding (codec_sbc_esp.c),
 * because espressif/esp_audio_codec ships only target binaries. It produces
 * frames of the exact length a real encoder would, filled with a pattern the
 * tests can check: the SBC syncword, then the running frame index.
 */

#include <stdlib.h>
#include <string.h>

#include "codec_priv.h"
#include "sbc_lib_stub.h"

sbc_stub_state_t sbc_stub;

esp_err_t codec_sbc_lib_open(const codec_sbc_params_t *p, void **lib)
{
    if (sbc_stub.fail_open) {
        return ESP_ERR_NO_MEM;
    }
    sbc_stub.opened = *p;
    sbc_stub.open_count++;
    sbc_stub.frame_index = 0;
    *lib = &sbc_stub;
    return ESP_OK;
}

int codec_sbc_lib_encode(void *lib, const codec_sbc_params_t *p, const int16_t *pcm,
                         uint32_t n_frames, uint8_t *out, size_t out_cap)
{
    (void)pcm;
    if (lib != &sbc_stub || (size_t)n_frames * p->frame_len > out_cap) {
        return -1;
    }
    for (uint32_t i = 0; i < n_frames; i++) {
        uint8_t *f = out + (size_t)i * p->frame_len;
        memset(f, 0, p->frame_len);
        f[0] = 0x9C;
        f[1] = (uint8_t)sbc_stub.frame_index;
        f[2] = (uint8_t)(sbc_stub.frame_index >> 8);
        sbc_stub.frame_index++;
    }
    sbc_stub.encode_calls++;
    return (int)(n_frames * p->frame_len);
}

void codec_sbc_lib_reset(void *lib)
{
    (void)lib;
    sbc_stub.frame_index = 0;
    sbc_stub.reset_count++;
}

void codec_sbc_lib_close(void *lib)
{
    (void)lib;
    sbc_stub.close_count++;
}
