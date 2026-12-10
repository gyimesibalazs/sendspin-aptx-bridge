/*
 * Bridge application: a Sendspin player on Wi-Fi (Music Assistant) that plays
 * through a Bluetooth speaker (A2DP, aptX HD or aptX preferred, SBC as fallback).
 *
 * Start-up order: NVS, default event loop, settings, Wi-Fi station, serial
 * console, PCM pipe, Bluetooth source, Sendspin player, statistics task.
 *
 * The application task (core 0, low priority) owns the glue between the
 * settings and bt_source (speaker and codec changes apply at once; an
 * address found by searching for the speaker's name is stored), owns the
 * PCM pipe and its format, and prints the statistics lines.
 *
 * Audio format: the pipe runs at the "rate" setting and, with "bits" 24,
 * carries 24-bit samples as long as the codec can use them: when the codec
 * preference excludes aptX HD, or the speaker link negotiated another codec,
 * the pipe is 16-bit and Sendspin is asked for 16 bits, which saves Wi-Fi
 * air time and decoding for bits the codec would drop. A change of format
 * builds a new pipe and hands it to the Sendspin player (client restart:
 * the running stream ends, the server reconnects within seconds, and
 * playback may have to be started again) and to bt_source (same rate: the
 * stream restarts at once; a new rate: the speaker link reconnects with
 * endpoints at that rate, a few seconds of silence). The statistics lines:
 *   STATS  Bluetooth link and stream task, pipe, CPU idle, heap
 *          (the proof of concept's format)
 *   LATE   lateness histogram and stream counters
 *   BT     stack reports counted from its log (congestion, queue overflow,
 *          drops) and the stream task's timing broken down by part
 *   SS     Sendspin: connection, stream, audio accounting, volume, delay
 *   TASKS  CPU use per task since the previous TASKS line
 *   STACKS free stack (high-water mark, bytes) per task, with TASKS
 *
 * Console commands besides the settings ones (see cfg_console.h) and
 * "sendspin" (see sendspin_player.h):
 *   bt scan          forget the found speaker address, search by name again
 *   bt pair [s]      be discoverable for s seconds (default 120)
 *   bt disc          drop the link (it reconnects)
 *   bt unpair        remove the bond with the current speaker, search by name
 *   bt stats         print the statistics lines now
 *   bt log quiet|show  suppress (default) or print the stack's per-packet
 *                    congestion and queue-overflow lines (always counted)
 *   bt log sync|async  diagnostics: write log lines synchronously (the
 *                    default esp_log behaviour) or through the buffer
 *   bt timer isr|task  wake the stream task from the timer interrupt
 *                    (default when supported) or from the esp_timer task
 *   bt coex bt|wifi|balance  diagnostics: radio coexistence preference
 *                    while streaming (default balance; not stored)
 *   bt role master|any  ask for the piconet master role on the audio link
 *                    (default master) or accept the role the speaker sets;
 *                    stored (setting bt_role)
 *   bt link          log role, packet types, transmit power, features
 *   bt txpwr MIN MAX|default  diagnostics: BR/EDR power levels 0..7
 *   bt pkt HEX|default  diagnostics: allowed ACL packet types mask
 *   bt afh auto|off|FIRST LAST  keep Bluetooth off the Wi-Fi channel
 *                    (default auto; auto/off stored as setting bt_afh), or
 *                    mark a fixed channel range bad until the next reboot
 *   bt hdpkt OCTETS  diagnostics: aptX HD packet size, from the next connect
 * With CONFIG_SPEAKER_CTL (off by default) also "spk", which reads the
 * speaker's settings over its vendor control channel (see speaker_ctl.h).
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "app_log.h"
#include "audio_pipe.h"
#include "bt_source.h"
#include "cfg_console.h"
#include "cfg_settings.h"
#include "cfg_wifi.h"
#include "codec.h"
#include "mem_report.h"
#include "sendspin_player.h"
#if CONFIG_SPEAKER_CTL
#include "speaker_ctl.h"
#endif

static const char *TAG = "bridge";

#define STATS_PERIOD_MS  10000
#define TASKS_EVERY      6        /* per-task CPU line every 6th statistics period */
#define MAX_TASKS        40
#define APP_TASK_STACK   4096

#ifndef BRIDGE_SOFTWARE_VERSION
#define BRIDGE_SOFTWARE_VERSION "0.1.0"
#endif

typedef enum {
    APP_MSG_PEER_FOUND,   /* .addr */
    APP_MSG_CFG,          /* .key */
    APP_MSG_STATS,        /* print statistics now */
    APP_MSG_CODEC,        /* .codec: the speaker link negotiated a codec */
} app_msg_id_t;

typedef struct {
    app_msg_id_t id;
    union {
        uint8_t addr[6];
        cfg_key_t key;
        bt_source_codec_t codec;
    };
} app_msg_t;

static audio_pipe_t *s_pipe;
static uint32_t s_ring_ms;
/* Codec of the last negotiated configuration; NONE until the first one. */
static bt_source_codec_t s_link_codec = BT_SOURCE_CODEC_NONE;
static QueueHandle_t s_app_q;

static void nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* The partition layout or NVS format changed: start with an empty store. */
        ESP_LOGW(TAG, "NVS unusable (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

static void app_post(const app_msg_t *m)
{
    if (s_app_q == NULL || xQueueSend(s_app_q, m, 0) != pdTRUE) {
        ESP_LOGW(TAG, "application queue full; message %d dropped", (int)m->id);
    }
}

static bt_source_codec_pref_t codec_pref(cfg_codec_t c)
{
    switch (c) {
    case CFG_CODEC_APTX:
        return BT_SOURCE_CODEC_PREF_APTX;
    case CFG_CODEC_SBC:
        return BT_SOURCE_CODEC_PREF_SBC;
    case CFG_CODEC_APTXHD:
        return BT_SOURCE_CODEC_PREF_APTX_HD;
    default:
        return BT_SOURCE_CODEC_PREF_AUTO;
    }
}

/* --- Bluetooth events (bt_source task: short, non-blocking) ----------------------------- */

static const char *button_name(bt_source_button_t b)
{
    static const char *names[] = { "play", "pause", "stop", "next", "previous", "volume up", "volume down" };
    return (unsigned)b < sizeof(names) / sizeof(names[0]) ? names[b] : "?";
}

static void on_bt_event(const bt_source_event_t *evt, void *ctx)
{
    (void)ctx;
    sendspin_player_bt_event(evt);
    switch (evt->id) {
    case BT_SOURCE_EVT_STATE:
        ESP_LOGI(TAG, "speaker link: %s", bt_source_state_name(evt->state));
        break;
    case BT_SOURCE_EVT_CODEC:
        ESP_LOGI(TAG, "codec %s %" PRIu32 " Hz %u-bit input mtu %u payload %u frames/packet %u (%" PRIu32
                      " us) bitpool %u",
                 bt_source_codec_name(evt->codec.codec), evt->codec.rate_hz, evt->codec.enc_bits,
                 evt->codec.audio_mtu, evt->codec.payload_max, evt->codec.frames_per_packet, evt->codec.packet_us,
                 evt->codec.sbc_bitpool);
        {
            /* The pipe's width follows the codec: handled in the application task. */
            app_msg_t m = { .id = APP_MSG_CODEC, .codec = evt->codec.codec };
            app_post(&m);
        }
        break;
    case BT_SOURCE_EVT_PEER_FOUND: {
        ESP_LOGI(TAG, "speaker found: %02x:%02x:%02x:%02x:%02x:%02x \"%s\"", evt->peer.addr[0], evt->peer.addr[1],
                 evt->peer.addr[2], evt->peer.addr[3], evt->peer.addr[4], evt->peer.addr[5], evt->peer.name);
        /* Stored by the application task: a flash write does not belong in
         * the Bluetooth task. */
        app_msg_t m = { .id = APP_MSG_PEER_FOUND };
        memcpy(m.addr, evt->peer.addr, 6);
        app_post(&m);
        break;
    }
    case BT_SOURCE_EVT_REMOTE_VOLUME:
        ESP_LOGI(TAG, "speaker volume %u %%", evt->volume);
        break;
    case BT_SOURCE_EVT_ABS_VOLUME:
        ESP_LOGI(TAG, "absolute volume %s", evt->abs_volume_supported ? "supported" : "not available");
        break;
    case BT_SOURCE_EVT_BUTTON:
        ESP_LOGI(TAG, "speaker button %s", button_name(evt->button));
        break;
    }
}

static void on_cfg_change(cfg_key_t key, void *ctx)
{
    (void)ctx;
    if (key == CFG_KEY_SPEAKER || key == CFG_KEY_CODEC || key == CFG_KEY_BT_AFH || key == CFG_KEY_BT_ROLE ||
        key == CFG_KEY_RATE || key == CFG_KEY_BITS || key == CFG_KEY_ALL) {
        app_msg_t m = { .id = APP_MSG_CFG, .key = key };
        app_post(&m);
    }
}

/* Applies the stored speaker target to bt_source: the address wins, the name
 * is searched for when there is no address; neither stops connecting. */
static void apply_speaker(void)
{
    uint8_t addr[6];
    char name[CFG_SPEAKER_NAME_MAX];
    bool have_addr = cfg_get_speaker_addr(addr);
    cfg_get_speaker_name(name);
    esp_err_t err = bt_source_set_target(have_addr ? addr : NULL, name[0] ? name : NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "speaker target: %s", esp_err_to_name(err));
    }
}

/* --- Audio format ------------------------------------------------------------------------ */

/* Whether the codec preference lets aptX HD be used at all. */
static bool pref_allows_hd(void)
{
#if CODEC_APTX_HD_ENABLED
    cfg_codec_t c = cfg_get_codec();
    return c == CFG_CODEC_AUTO || c == CFG_CODEC_APTXHD;
#else
    return false;
#endif
}

/* Sample width the pipe should have: 24 only while aptX HD can carry it. */
static unsigned wanted_bits(void)
{
    if (cfg_get_bits() != 24 || !pref_allows_hd()) {
        return 16;
    }
    return (s_link_codec == BT_SOURCE_CODEC_NONE || s_link_codec == BT_SOURCE_CODEC_APTX_HD) ? 24 : 16;
}

/* Bring the pipe to the wanted format (application task). */
static void apply_audio_format(void)
{
    uint32_t rate = cfg_get_rate();
    unsigned bits = wanted_bits();
    if (s_pipe != NULL && audio_pipe_rate(s_pipe) == rate && audio_pipe_bits(s_pipe) == bits) {
        return;
    }
    ESP_LOGI(TAG, "audio format %" PRIu32 " Hz %u-bit -> %" PRIu32 " Hz %u-bit", audio_pipe_rate(s_pipe),
             audio_pipe_bits(s_pipe), rate, bits);
    audio_pipe_t *np = audio_pipe_create_fmt(AUDIO_PIPE_FRAMES_FROM_MS_AT(s_ring_ms, rate), rate, bits);
    if (np == NULL) {
        ESP_LOGE(TAG, "no memory for a %" PRIu32 " ms pipe at %" PRIu32 " Hz %u-bit; format unchanged", s_ring_ms,
                 rate, bits);
        return;
    }
    esp_err_t e1 = sendspin_player_set_pipe(np, s_ring_ms);
    esp_err_t e2 = bt_source_set_pipe(np);
    if (e1 != ESP_OK || e2 != ESP_OK) {
        /* One side may still use the old pipe: keep it rather than free it under its reader. */
        ESP_LOGE(TAG, "pipe handover: sendspin %s, bt_source %s; old pipe kept", esp_err_to_name(e1),
                 esp_err_to_name(e2));
        s_pipe = np;
        return;
    }
    audio_pipe_destroy(s_pipe);
    s_pipe = np;
    mem_report_log("pipe");
}

/* --- Statistics ------------------------------------------------------------------------- */

static uint64_t s_last_idle[2];
static int64_t s_last_t;

static void stats_line(void)
{
    bt_source_stats_t st;
    bt_source_get_stats(&st, true);
    bt_source_link_info_t li;
    bt_source_get_link_info(&li);
    audio_pipe_stats_t ps;
    audio_pipe_get_stats(s_pipe, &ps, true);

    int64_t t = esp_timer_get_time();
    float idle[2] = { 0, 0 };
    for (int c = 0; c < 2; c++) {
        uint64_t v = ulTaskGetIdleRunTimeCounterForCore(c);
        if (s_last_t != 0 && t > s_last_t) {
            idle[c] = 100.0f * (float)(v - s_last_idle[c]) / (float)(t - s_last_t);
        }
        s_last_idle[c] = v;
    }
    s_last_t = t;

    const uint32_t icaps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG,
             "STATS t=%" PRId64 " st=%s codec=%s/%s mtu=%u pl=%u fpp=%u pkts=%" PRIu32 " qfull=%" PRIu32
             " err=%" PRIu32 " alloc=%" PRIu32 " late=%" PRIu32 " latemax=%" PRIu32 "us@%.2f resync=%" PRIu32
             " work=%" PRIu32 "/%" PRIu32 "us under=%" PRIu64 "/%" PRIu32 " fill=%" PRIu32 " rssi=%d%s"
             " idle0=%.1f idle1=%.1f heap=%u min=%u blk=%u psram=%u stk=%" PRIu32 " fmt=%" PRIu32 "/%u>%u",
             t / 1000000, bt_source_state_name(st.state), bt_source_codec_name(st.codec),
             bt_source_codec_pref_name(st.codec_pref), st.audio_mtu, st.payload_max, st.frames_per_packet,
             st.packets_sent, st.send_fail_full, st.send_fail_other, st.alloc_fail, st.late, st.win_late_max_us,
             (double)st.win_late_max_at_us / 1e6, st.resyncs, st.win_work_avg_us, st.win_work_max_us,
             ps.underrun_frames, ps.underruns, ps.fill, st.rssi_delta, st.rssi_valid ? "" : "?", (double)idle[0],
             (double)idle[1], (unsigned)heap_caps_get_free_size(icaps),
             (unsigned)heap_caps_get_minimum_free_size(icaps), (unsigned)heap_caps_get_largest_free_block(icaps),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             st.stack_free_min, st.rate_hz, st.pipe_bits, st.enc_bits);

    char hist[96];
    size_t o = 0;
    for (int i = 0; i < BT_SOURCE_LATE_HIST_BINS && o < sizeof(hist) - 12; i++) {
        o += (size_t)snprintf(hist + o, sizeof(hist) - o, "%s%" PRIu32, i ? "," : "", st.late_hist[i]);
    }
    ESP_LOGI(TAG, "LATE hist(<=250,500,1k,2k,5k,10k,15k,>15k us)=[%s] real=%" PRIu64 " sil=%" PRIu64
                  " starts=%" PRIu32 " conn=%" PRIu32 "/%" PRIu32 " disc=%" PRIu32 " slip=%" PRId64 "us",
             hist, st.real_frames, st.silence_frames, st.stream_starts, st.connects, st.connect_attempts,
             st.disconnects, st.slip_us);

    ESP_LOGI(TAG,
             "BT cong=%" PRIu32 "/%" PRIu32 "ep maxep=%" PRIu32 " txqovf=%" PRIu32 " mdrop=%" PRIu32 " bterr=%" PRIu32
             " role=%s pkt=%04x txp=%d..%d coex=%s timer=%s tlate=%" PRIu32 " read=%" PRIu32 " enc=%" PRIu32 "/%" PRIu32 " alloc=%" PRIu32
             " send=%" PRIu32 "us log=%s/%s drop=%" PRIu32,
             st.cong, st.cong_episodes, st.cong_episode_max, st.txq_overflow, st.media_drop, st.bt_log_errors,
             li.role == 0 ? "m" : li.role == 1 ? "s" : "?", li.pkt_types, li.tx_power_min,
             li.tx_power_max,
             bt_source_coex_pref() == BT_SOURCE_COEX_BT ? "bt" : bt_source_coex_pref() == BT_SOURCE_COEX_WIFI ? "wifi" : "balance",
             bt_source_timer_isr() ? "isr" : "task", st.win_timer_late_max_us, st.win_read_max_us,
             st.win_enc_avg_us, st.win_enc_max_us, st.win_alloc_max_us, st.win_send_max_us,
             app_log_async() ? "async" : "sync", bt_source_log_quiet() ? "quiet" : "show", app_log_dropped());

    sendspin_player_stats_t ss;
    sendspin_player_get_stats(&ss);
    wifi_link_info_t wl;
    wifi_get_link_info(&wl);
    ESP_LOGI(TAG,
             "SS conn=%s sync=%s%+" PRId32 "us stream=%s/%" PRIu32 "/%" PRIu32 " audio=%s avail=%d"
             " in=%" PRIu64 " rep=%" PRIu64 " forced=%" PRIu64 " disc=%" PRIu64 " flush=%" PRIu64 " pipe_in=%" PRIu64
             " short=%" PRIu32 " vol=%u%s delay=%u buf=%" PRIu32 " starts=%" PRIu32 " cmds=%" PRIu32
             " stk=%" PRIu32 " wifi=%s/%d/ch%u/rc%" PRIu32 " offer=%" PRIu32 "/%u got=%s/%" PRIu32 "/%u",
             !ss.running ? "stopped" : !ss.connected ? "none" : ss.paired ? "paired" : "guest",
             ss.time_synced ? "yes" : "no", ss.sync_error_us, ss.streaming ? "on" : "off", ss.stream_starts,
             ss.stream_ends, ss.discarding ? "discard" : "speaker", ss.available, ss.frames_written,
             ss.frames_reported, ss.frames_forced, ss.frames_discarded, ss.frames_flushed, ps.frames_in,
             ss.short_writes, ss.volume, ss.muted ? "m" : "", ss.output_delay_ms, ss.buffer_bytes, ss.client_starts,
             ss.commands_sent, ss.task_stack_free, wl.ready ? "up" : "down", wl.rssi, wl.channel, wl.reconnects,
             ss.pipe_rate, ss.pipe_bits, sendspin_player_codec_name(ss.stream_codec), ss.stream_rate,
             ss.stream_bits);
}

static TaskStatus_t s_ts[MAX_TASKS];
static struct {
    UBaseType_t num;
    configRUN_TIME_COUNTER_TYPE rt;
} s_prev_rt[MAX_TASKS];
static unsigned s_prev_n;
static configRUN_TIME_COUNTER_TYPE s_prev_total;

/* CPU use per task since the previous call, in percent of one core. */
static void tasks_line(void)
{
    configRUN_TIME_COUNTER_TYPE total = 0;
    UBaseType_t n = uxTaskGetSystemState(s_ts, MAX_TASKS, &total);
    configRUN_TIME_COUNTER_TYPE dt = total - s_prev_total;
    char out[480];
    size_t o = 0;
    for (UBaseType_t i = 0; i < n; i++) {
        configRUN_TIME_COUNTER_TYPE prev = 0;
        for (unsigned k = 0; k < s_prev_n; k++) {
            if (s_prev_rt[k].num == s_ts[i].xTaskNumber) {
                prev = s_prev_rt[k].rt;
                break;
            }
        }
        float pct = dt ? 100.0f * (float)(s_ts[i].ulRunTimeCounter - prev) / (float)dt : 0.0f;
        if (pct >= 0.3f && o < sizeof(out) - 32) {
            BaseType_t core = xTaskGetCoreID(s_ts[i].xHandle);
            o += (size_t)snprintf(out + o, sizeof(out) - o, " %s/%c:%.1f", s_ts[i].pcTaskName,
                                  core == tskNO_AFFINITY ? '*' : (char)('0' + core), (double)pct);
        }
    }
    for (UBaseType_t i = 0; i < n && i < MAX_TASKS; i++) {
        s_prev_rt[i].num = s_ts[i].xTaskNumber;
        s_prev_rt[i].rt = s_ts[i].ulRunTimeCounter;
    }
    s_prev_n = n < MAX_TASKS ? n : MAX_TASKS;
    s_prev_total = total;
    ESP_LOGI(TAG, "TASKS %% of one core, name/core:%s", out);

    o = 0;
    for (UBaseType_t i = 0; i < n && o < sizeof(out) - 32; i++) {
        o += (size_t)snprintf(out + o, sizeof(out) - o, " %s:%u", s_ts[i].pcTaskName,
                              (unsigned)s_ts[i].usStackHighWaterMark);
    }
    ESP_LOGI(TAG, "STACKS free bytes:%s", out);
}

/* --- Application task ------------------------------------------------------------------- */

/* Bluetooth hop set follows the Wi-Fi channel.
 *
 * The station's 20 MHz channel and the Bluetooth channels under it share
 * the air: while Bluetooth hops there it collides with the access point's
 * frames to this device and with every other station on that channel, and
 * both sides retransmit, which costs the audio link air time it does not
 * have to spare. The Wi-Fi channel plus a guard band is therefore marked
 * bad in the AFH host channel classification. The controller uses it for
 * the hop set when this device is piconet master (see bt_source's role
 * setting); as slave it is only a report to the speaker. The channel is
 * checked on every stats period, so a reconnect to another channel is
 * followed within one period; bt_source re-applies it on each connection. */
#define AFH_GUARD_MHZ 2
static bool s_afh_auto = true;
static uint8_t s_afh_chan;

static void afh_follow_wifi(bool force)
{
    if (!s_afh_auto) {
        return;
    }
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK || ap.primary < 1 || ap.primary > 14) {
        return;
    }
    if (ap.primary == s_afh_chan && !force) {
        return;
    }
    int f = ap.primary == 14 ? 2484 : 2407 + 5 * ap.primary;
    int lo = f - 10 - AFH_GUARD_MHZ - 2402, hi = f + 10 + AFH_GUARD_MHZ - 2402;
    if (lo < 0) {
        lo = 0;
    }
    if (hi > 78) {
        hi = 78;
    }
    if (lo > hi) {
        return;
    }
    bt_source_link_cfg_t lc;
    bt_source_get_link_cfg(&lc);
    lc.afh_bad_first = (uint8_t)lo;
    lc.afh_bad_last = (uint8_t)hi;
    if (bt_source_set_link_cfg(&lc) == ESP_OK) {
        s_afh_chan = ap.primary;
        ESP_LOGI(TAG, "AFH: Wi-Fi channel %u, Bluetooth channels %d..%d marked bad", ap.primary, lo, hi);
    }
}

/* Applies the stored link settings (bt_afh, bt_role) to bt_source. */
static void apply_link_settings(void)
{
    bt_source_link_cfg_t lc;
    bt_source_get_link_cfg(&lc);
    lc.master = cfg_get_bt_master();
    s_afh_auto = cfg_get_bt_afh_auto();
    if (!s_afh_auto) {
        s_afh_chan = 0;
        lc.afh_bad_first = 1; /* none */
        lc.afh_bad_last = 0;
    }
    bt_source_set_link_cfg(&lc);
    afh_follow_wifi(true);
}

static void app_task(void *arg)
{
    (void)arg;
    TickType_t next = xTaskGetTickCount() + pdMS_TO_TICKS(STATS_PERIOD_MS);
    unsigned k = 0;
    tasks_line();
    for (;;) {
        TickType_t now = xTaskGetTickCount();
        TickType_t wait = (TickType_t)(next - now) > pdMS_TO_TICKS(STATS_PERIOD_MS) ? 0 : next - now;
        app_msg_t m;
        if (xQueueReceive(s_app_q, &m, wait) == pdTRUE) {
            switch (m.id) {
            case APP_MSG_PEER_FOUND: {
                /* Keep the found address so later connections page it
                 * directly; the stored name stays as the fallback. */
                esp_err_t err = cfg_set_speaker_addr(m.addr);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "storing the speaker address: %s", esp_err_to_name(err));
                }
                break;
            }
            case APP_MSG_CFG:
                if (m.key == CFG_KEY_SPEAKER || m.key == CFG_KEY_ALL) {
                    apply_speaker();
                }
                if (m.key == CFG_KEY_CODEC || m.key == CFG_KEY_ALL) {
                    bt_source_set_codec_pref(codec_pref(cfg_get_codec()));
                }
                if (m.key == CFG_KEY_CODEC || m.key == CFG_KEY_RATE || m.key == CFG_KEY_BITS ||
                    m.key == CFG_KEY_ALL) {
                    apply_audio_format();
                }
                if (m.key == CFG_KEY_BT_AFH || m.key == CFG_KEY_BT_ROLE || m.key == CFG_KEY_ALL) {
                    apply_link_settings();
                }
                break;
            case APP_MSG_STATS:
                stats_line();
                tasks_line();
                break;
            case APP_MSG_CODEC:
                /* NONE (no encoder) says nothing about the speaker: keep the last codec, so a
                 * reconnect does not switch the width back and forth. */
                if (m.codec != BT_SOURCE_CODEC_NONE) {
                    s_link_codec = m.codec;
                    apply_audio_format();
                }
                break;
            }
            continue;
        }
        next += pdMS_TO_TICKS(STATS_PERIOD_MS);
        afh_follow_wifi(false);
        stats_line();
        if (++k % TASKS_EVERY == 0) {
            tasks_line();
        }
    }
}

/* --- Console ------------------------------------------------------------------------------- */

static int cmd_bt(int argc, char **argv)
{
    const char *sub = argc > 1 ? argv[1] : "";
    esp_err_t err = ESP_OK;
    if (strcmp(sub, "scan") == 0 && argc == 2) {
        /* A stored address would win over the name: drop it. */
        err = cfg_set_speaker_addr(NULL);
        if (err == ESP_OK) {
            err = bt_source_scan();
        }
    } else if (strcmp(sub, "pair") == 0 && argc <= 3) {
        uint32_t s = 120;
        if (argc == 3 && !cfg_parse_uint(argv[2], 0, 3600, &s)) {
            cfg_console_reply(false, "usage: bt pair [seconds 0..3600]");
            return 0;
        }
        err = bt_source_pairing_window(s);
    } else if (strcmp(sub, "disc") == 0 && argc == 2) {
        err = bt_source_disconnect();
    } else if (strcmp(sub, "unpair") == 0 && argc == 2) {
        /* The next connection pairs anew, which needs the speaker in pairing mode. */
        bt_source_stats_t st;
        bt_source_get_stats(&st, false);
        if (st.peer_valid) {
            esp_bd_addr_t a;
            memcpy(a, st.peer_addr, sizeof(a));
            esp_bt_gap_remove_bond_device(a);
        }
        err = cfg_set_speaker_addr(NULL);
        if (err == ESP_OK) {
            err = bt_source_scan();
        }
    } else if (strcmp(sub, "stats") == 0 && argc == 2) {
        app_msg_t m = { .id = APP_MSG_STATS };
        app_post(&m);
    } else if (strcmp(sub, "log") == 0 && argc == 3 &&
               (strcmp(argv[2], "quiet") == 0 || strcmp(argv[2], "show") == 0)) {
        bt_source_log_set_quiet(strcmp(argv[2], "quiet") == 0);
    } else if (strcmp(sub, "log") == 0 && argc == 3 &&
               (strcmp(argv[2], "sync") == 0 || strcmp(argv[2], "async") == 0)) {
        app_log_set_async(strcmp(argv[2], "async") == 0);
    } else if (strcmp(sub, "coex") == 0 && argc == 3 &&
               (strcmp(argv[2], "bt") == 0 || strcmp(argv[2], "wifi") == 0 || strcmp(argv[2], "balance") == 0)) {
        bt_source_set_coex_pref(strcmp(argv[2], "bt") == 0     ? BT_SOURCE_COEX_BT
                                : strcmp(argv[2], "wifi") == 0 ? BT_SOURCE_COEX_WIFI
                                                               : BT_SOURCE_COEX_BALANCE);
    } else if (strcmp(sub, "txpwr") == 0 && (argc == 3 || argc == 4)) {
        bt_source_link_cfg_t lc;
        bt_source_get_link_cfg(&lc);
        uint32_t lo = 0, hi = 0;
        if (argc == 3 && strcmp(argv[2], "default") == 0) {
            lc.tx_power_min = lc.tx_power_max = -1;
        } else if (argc == 4 && cfg_parse_uint(argv[2], 0, 7, &lo) && cfg_parse_uint(argv[3], 0, 7, &hi) && lo <= hi) {
            lc.tx_power_min = (int8_t)lo;
            lc.tx_power_max = (int8_t)hi;
        } else {
            cfg_console_reply(false, "usage: bt txpwr MIN MAX (0..7, 7 = +9 dBm) | default");
            return 0;
        }
        err = bt_source_set_link_cfg(&lc);
    } else if (strcmp(sub, "pkt") == 0 && argc == 3) {
        bt_source_link_cfg_t lc;
        bt_source_get_link_cfg(&lc);
        char *end = NULL;
        unsigned long v = strtoul(argv[2], &end, 16);
        if (strcmp(argv[2], "default") == 0) {
            v = 0;
        } else if (end == argv[2] || *end != '\0' || v > 0xffff) {
            cfg_console_reply(false, "usage: bt pkt HEXMASK | default");
            return 0;
        }
        lc.acl_pkt_types = (uint16_t)v;
        err = bt_source_set_link_cfg(&lc);
    } else if (strcmp(sub, "afh") == 0 && (argc == 3 || argc == 4)) {
        bt_source_link_cfg_t lc;
        bt_source_get_link_cfg(&lc);
        uint32_t lo = 0, hi = 0;
        if (argc == 3 && (strcmp(argv[2], "auto") == 0 || strcmp(argv[2], "off") == 0)) {
            /* stored; applied through the change notification */
            err = cfg_set_bt_afh_auto(strcmp(argv[2], "auto") == 0);
            cfg_console_reply(err == ESP_OK, "bt_afh=%s%s", argv[2], err == ESP_OK ? " (stored)" : "");
            return 0;
        } else if (argc == 4 && cfg_parse_uint(argv[2], 0, 78, &lo) && cfg_parse_uint(argv[3], 0, 78, &hi) && lo <= hi) {
            s_afh_auto = false;
            s_afh_chan = 0;
            lc.afh_bad_first = (uint8_t)lo;
            lc.afh_bad_last = (uint8_t)hi;
        } else {
            cfg_console_reply(false, "usage: bt afh auto | off | FIRST LAST (channels 0..78)");
            return 0;
        }
        err = bt_source_set_link_cfg(&lc);
    } else if (strcmp(sub, "role") == 0 && argc == 3 &&
               (strcmp(argv[2], "master") == 0 || strcmp(argv[2], "any") == 0)) {
        err = cfg_set_bt_master(strcmp(argv[2], "master") == 0);
        cfg_console_reply(err == ESP_OK, "bt_role=%s%s", argv[2], err == ESP_OK ? " (stored)" : "");
        return 0;
    } else if (strcmp(sub, "link") == 0 && argc == 2) {
        err = bt_source_log_link();
#if CODEC_APTX_HD_ENABLED
    } else if (strcmp(sub, "hdpkt") == 0 && argc == 3) {
        uint32_t v = 0;
        if (!cfg_parse_uint(argv[2], 0, 1200, &v)) {
            cfg_console_reply(false, "usage: bt hdpkt OCTETS (0 = default; next encoder open)");
            return 0;
        }
        cfg_console_reply(true, "aptX HD packet %u octets", codec_aptx_hd_set_packet_octets((uint16_t)v));
        return 0;
#endif
    } else if (strcmp(sub, "timer") == 0 && argc == 3 &&
               (strcmp(argv[2], "isr") == 0 || strcmp(argv[2], "task") == 0)) {
        bt_source_set_timer_isr(strcmp(argv[2], "isr") == 0);
    } else {
        cfg_console_reply(false, "usage: bt scan|pair [s]|disc|unpair|stats|log quiet|show|sync|async|timer isr|task|coex bt|wifi|balance|role master|any|link|txpwr|pkt|afh|hdpkt");
        return 0;
    }
    if (err != ESP_OK) {
        cfg_console_reply(false, "%s", esp_err_to_name(err));
    } else {
        cfg_console_reply(true, "bt %s", sub);
    }
    return 0;
}

static const esp_console_cmd_t s_bt_cmd = {
    .command = "bt",
    .help = "Bluetooth: search by name again, be discoverable, drop the link, forget the bond, statistics, "
            "stack log lines, stream timer",
    .hint = "scan|pair [s]|disc|unpair|stats|log quiet|show|sync|async|timer isr|task|coex bt|wifi|balance|role master|any|link|txpwr|pkt|afh|hdpkt",
    .func = cmd_bt,
};

static void bt_status(char *buf, size_t len, void *ctx)
{
    (void)ctx;
    bt_source_stats_t st;
    bt_source_get_stats(&st, false);
    snprintf(buf, len, "speaker=%s codec=%s", bt_source_state_name(st.state), bt_source_codec_name(st.codec));
}

/* --- Entry -------------------------------------------------------------------------------- */

void app_main(void)
{
    /* First: every task that logs from here on is decoupled from the console. */
    app_log_start();
    bt_source_log_tap_start(true);
    mem_report_boot_info();
    mem_report_require_psram();
    mem_report_log("boot");

    nvs_init();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    /* An NVS failure leaves defaults in RAM; the device stays usable. */
    esp_err_t err = cfg_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "settings: %s", esp_err_to_name(err));
    }

    s_app_q = xQueueCreate(8, sizeof(app_msg_t));
    ESP_ERROR_CHECK(s_app_q != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(cfg_on_change(on_cfg_change, NULL));

    ESP_ERROR_CHECK(wifi_start_sta());

    cfg_console_register(&s_bt_cmd);
    cfg_status_register(bt_status, NULL);
    ESP_ERROR_CHECK(cfg_console_start());

    uint32_t ring_ms = cfg_get_ring_ms();
    uint32_t rate = cfg_get_rate();
    unsigned bits = wanted_bits();
    s_ring_ms = ring_ms;
    s_pipe = audio_pipe_create_fmt(AUDIO_PIPE_FRAMES_FROM_MS_AT(ring_ms, rate), rate, bits);
    if (s_pipe == NULL) {
        ESP_LOGE(TAG, "no memory for the audio pipe (%" PRIu32 " ms, %" PRIu32 " Hz, %u-bit)", ring_ms, rate, bits);
        abort();
    }

    /* Static: app_main returns, bt_source may keep the pointers. */
    static uint8_t addr[6];
    static char spk_name[CFG_SPEAKER_NAME_MAX];
    static char name[CFG_PLAYER_NAME_MAX];
    bool have_addr = cfg_get_speaker_addr(addr);
    cfg_get_speaker_name(spk_name);
    cfg_get_player_name(name);
    bt_source_config_t bc = BT_SOURCE_CONFIG_DEFAULT();
    bc.device_name = name;
    bc.target_addr = have_addr ? addr : NULL;
    bc.target_name = spk_name[0] ? spk_name : NULL;
    bc.codec_pref = codec_pref(cfg_get_codec());
    bc.event_cb = on_bt_event;
    bc.pipe = s_pipe;
    apply_link_settings();
    ESP_ERROR_CHECK(bt_source_init(&bc));
#if CONFIG_SPEAKER_CTL
    /* Registers the console command only; the stack parts start at the first query. */
    err = speaker_ctl_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "speaker control: %s", esp_err_to_name(err));
    }
#endif

    sendspin_player_config_t sc = SENDSPIN_PLAYER_CONFIG_DEFAULT();
    sc.pipe = s_pipe;
    sc.pipe_ms = ring_ms;
    sc.software_version = BRIDGE_SOFTWARE_VERSION;
    ESP_ERROR_CHECK(sendspin_player_start(&sc));
    mem_report_log("started");

    xTaskCreatePinnedToCore(app_task, "bridge", APP_TASK_STACK, NULL, 2, NULL, 0);
    ESP_LOGI(TAG, "bridge running (pipe %" PRIu32 " ms, %" PRIu32 " Hz, %u-bit); type 'help' for commands", ring_ms,
             rate, bits);
}
