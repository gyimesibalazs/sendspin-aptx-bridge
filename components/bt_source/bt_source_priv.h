/*
 * Internals shared by the bt_source sources.
 */

#ifndef BT_SOURCE_PRIV_H
#define BT_SOURCE_PRIV_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_a2dp_api.h"
#include "freertos/FreeRTOS.h"

#include "bt_source.h"
#include "codec.h"

/* --- stream task (bt_stream.c) --------------------------------------------- */

/* What the stream task needs for one stream; owned by the caller until bt_stream_stop() returns. */
typedef struct {
    const codec_ops_t *ops;
    codec_enc_t *enc;
    codec_plan_t plan;
    esp_a2d_conn_hdl_t conn;
} bt_stream_params_t;

esp_err_t bt_stream_init(int core, unsigned priority);

/* Start sending; the task must be stopped. Returns at once. */
void bt_stream_start(const bt_stream_params_t *p);

/* Stop sending and wait until the stream task no longer touches the encoder. */
void bt_stream_stop(void);

/* Whether the stream task is sending, and whether it gave up because the stack refused the stream. */
bool bt_stream_running(void);
bool bt_stream_stalled(void);

/* Only while the stream task is stopped: a running stream keeps the pipe it started with. */
void bt_stream_set_pipe(audio_pipe_t *pipe);
/* Sample width the encoder gets from a pipe of pipe_bits: 24 only where the codec carries it. */
unsigned bt_stream_enc_bits(const codec_ops_t *ops, unsigned pipe_bits);
void bt_stream_set_progress_cb(bt_source_progress_cb_t cb, void *ctx);
void bt_stream_get_progress(bt_source_progress_t *p);
void bt_stream_get_stats(bt_source_stats_t *st, bool reset_window);

/* --- log tap (bt_logtap.c) ------------------------------------------------- */

void bt_logtap_get(bt_source_stats_t *st, bool reset_window);

/* --- link settings (bt_link.c), called from the bt_source task --------------- */

void bt_link_set_cfg(const bt_source_link_cfg_t *c);
void bt_link_get_cfg(bt_source_link_cfg_t *c);
void bt_link_apply_tx_power(void);
void bt_link_apply_afh(void);
void bt_link_apply_pkt_types(const uint8_t peer[6]);
void bt_link_apply_role(const uint8_t peer[6]);
void bt_link_on_connected(const uint8_t peer[6]);
void bt_link_poll(const uint8_t peer[6]);
void bt_link_log_info(const uint8_t peer[6]);
void bt_link_get_info(bt_source_link_info_t *out);
void bt_link_reset_info(void);
/* GAP callback context: packet type and AFH results. */
void bt_link_on_gap(int event, const void *param);

/* --- NVS (bt_source_nvs.c)-------------------------------------------------- */

bool bt_nvs_load_peer(uint8_t addr[6], char *name, size_t name_len);
void bt_nvs_store_peer(const uint8_t addr[6], const char *name);
void bt_nvs_forget_peer(void);

#endif /* BT_SOURCE_PRIV_H */
