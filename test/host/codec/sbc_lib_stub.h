#ifndef SBC_LIB_STUB_H
#define SBC_LIB_STUB_H

#include "codec_priv.h"

typedef struct {
    codec_sbc_params_t opened;
    unsigned open_count, close_count, reset_count, encode_calls;
    uint32_t frame_index;
    int fail_open;
} sbc_stub_state_t;

extern sbc_stub_state_t sbc_stub;

#endif
