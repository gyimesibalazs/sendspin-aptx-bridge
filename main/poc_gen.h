#pragma once

#include "audio_pipe.h"

typedef enum {
    POC_GEN_TONE = 0,
    POC_GEN_MUSIC,
    POC_GEN_SILENCE,
} poc_gen_mode_t;

/* Start the generator task (core 0, low priority) writing into pipe. */
void poc_gen_start(audio_pipe_t *pipe, poc_gen_mode_t mode);
void poc_gen_set_mode(poc_gen_mode_t mode);
poc_gen_mode_t poc_gen_get_mode(void);
const char *poc_gen_mode_name(poc_gen_mode_t mode);
