/*
 * A2DP proof of concept: plays a generated test signal to the speaker through
 * bt_source (aptX HD or aptX preferred, SBC fallback) and logs a statistics line every
 * few seconds. Wi-Fi runs in station mode; periodic scanning as radio load
 * can be switched on to measure Bluetooth with coexistence active.
 *
 * Serial commands (UART0, 115200 baud, one per line):
 *   tone | music | silence      test signal
 *   start | stop                want audio / suspend the stream
 *   codec aptxhd|aptx|sbc|auto  codec preference (live switch)
 *   vol N                       speaker volume 0..100 (AVRCP, else PCM gain)
 *   scan                        forget the remembered speaker, search by name
 *   unpair                      as scan, and remove the pairing with the speaker
 *   pair [s]                    discoverable for s seconds (default 120)
 *   disc                        drop the link (it reconnects)
 *   wifi on|off                 periodic Wi-Fi scanning
 *   coex on|off                 A2DP hint to the Wi-Fi/Bluetooth coexistence scheduler (test)
 *   quiet on|off                hide/show the stack's per-packet congestion line
 *   stats                       statistics line now
 *   tasks                       CPU use per task since the last report
 *   help
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/uart.h"
#include "esp_err.h"
#include "esp_coexist.h"
#include "esp_gap_bt_api.h"
#include "sdkconfig.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "audio_pipe.h"
#include "boot_wifi.h"
#include "bt_source.h"
#include "codec.h"
#include "mem_report.h"
#include "poc_gen.h"
#include "poc_logtap.h"

static const char *TAG = "main";

#ifndef POC_SIGNAL
#define POC_SIGNAL POC_GEN_MUSIC
#endif
#ifdef CONFIG_POC_WIFI_SCAN
#define POC_WIFI_SCAN_AT_START true
#else
#define POC_WIFI_SCAN_AT_START false
#endif
#define STATS_PERIOD_MS  5000
#define TASKS_EVERY      6           /* per-task CPU line every 6th statistics period */
#define MAX_TASKS        40

static audio_pipe_t *s_pipe;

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

static const char *button_name(bt_source_button_t b)
{
    static const char *names[] = { "play", "pause", "stop", "next", "previous", "volume up", "volume down" };
    return (unsigned)b < sizeof(names) / sizeof(names[0]) ? names[b] : "?";
}

static void on_bt_event(const bt_source_event_t *evt, void *ctx)
{
    (void)ctx;
    switch (evt->id) {
    case BT_SOURCE_EVT_STATE:
        ESP_LOGI(TAG, "EVENT state %s", bt_source_state_name(evt->state));
        break;
    case BT_SOURCE_EVT_CODEC:
        ESP_LOGI(TAG, "EVENT codec %s mtu %u payload %u frames/packet %u (%" PRIu32 " us) bitpool %u",
                 bt_source_codec_name(evt->codec.codec), evt->codec.audio_mtu, evt->codec.payload_max,
                 evt->codec.frames_per_packet, evt->codec.packet_us, evt->codec.sbc_bitpool);
        break;
    case BT_SOURCE_EVT_PEER_FOUND:
        ESP_LOGI(TAG, "EVENT speaker found: %02x:%02x:%02x:%02x:%02x:%02x \"%s\"", evt->peer.addr[0],
                 evt->peer.addr[1], evt->peer.addr[2], evt->peer.addr[3], evt->peer.addr[4], evt->peer.addr[5],
                 evt->peer.name);
        break;
    case BT_SOURCE_EVT_REMOTE_VOLUME:
        ESP_LOGI(TAG, "EVENT speaker volume %u %%", evt->volume);
        break;
    case BT_SOURCE_EVT_ABS_VOLUME:
        ESP_LOGI(TAG, "EVENT absolute volume %s", evt->abs_volume_supported ? "supported" : "not available");
        break;
    case BT_SOURCE_EVT_BUTTON:
        ESP_LOGI(TAG, "EVENT button %s", button_name(evt->button));
        /* Proof of concept only: the speaker's buttons drive the test signal. */
        if (evt->button == BT_SOURCE_BUTTON_PLAY) {
            bt_source_stream_start();
        } else if (evt->button == BT_SOURCE_BUTTON_PAUSE || evt->button == BT_SOURCE_BUTTON_STOP) {
            bt_source_stream_stop();
        } else if (evt->button == BT_SOURCE_BUTTON_NEXT || evt->button == BT_SOURCE_BUTTON_PREVIOUS) {
            poc_gen_set_mode(poc_gen_get_mode() == POC_GEN_TONE ? POC_GEN_MUSIC : POC_GEN_TONE);
        }
        break;
    }
}

/* --- statistics line ------------------------------------------------------------------------- */

static uint64_t s_last_idle[2];
static int64_t s_last_t;

static void stats_line(void)
{
    bt_source_stats_t st;
    bt_source_get_stats(&st, true);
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
             " idle0=%.1f idle1=%.1f heap=%u min=%u psram=%u stk=%" PRIu32,
             t / 1000000, bt_source_state_name(st.state), bt_source_codec_name(st.codec),
             bt_source_codec_pref_name(st.codec_pref), st.audio_mtu, st.payload_max, st.frames_per_packet,
             st.packets_sent, st.send_fail_full, st.send_fail_other, st.alloc_fail, st.late, st.win_late_max_us,
             (double)st.win_late_max_at_us / 1e6, st.resyncs, st.win_work_avg_us, st.win_work_max_us, ps.underrun_frames, ps.underruns, ps.fill,
             st.rssi_delta, st.rssi_valid ? "" : "?", idle[0], idle[1],
             (unsigned)heap_caps_get_free_size(icaps), (unsigned)heap_caps_get_minimum_free_size(icaps),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), st.stack_free_min);

    poc_logtap_counts_t lc;
    poc_logtap_get(&lc);
    bt_source_link_info_t li;
    bt_source_get_link_info(&li);
    ESP_LOGI(TAG, "LINK cong=%" PRIu32 " (in scan %" PRIu32 ") episodes=%" PRIu32 " bta_drop=%" PRIu32
                  " avdt_drop=%" PRIu32 " txq_ovf=%" PRIu32 " bt_err=%" PRIu32 " wifi_scans=%" PRIu32
                  " role=%s pkt=%04x txp=%d..%d",
             lc.cong, lc.cong_in_scan, lc.episodes, lc.bta_drop, lc.avdt_drop, lc.txq_overflow, lc.bt_errors,
             boot_wifi_scan_count(), li.role == 0 ? "m" : li.role == 1 ? "s" : "?", li.pkt_types,
             li.tx_power_min, li.tx_power_max);
    poc_logtap_episode_t ep;
    while (poc_logtap_pop_episode(&ep)) {
        ESP_LOGI(TAG, "CONG at %.3f s: %" PRIu32 " events over %" PRId64 " ms%s", (double)ep.start_us / 1e6,
                 ep.events, (ep.end_us - ep.start_us) / 1000, ep.in_scan ? ", during Wi-Fi scan" : "");
    }

    char hist[96];
    size_t o = 0;
    for (int i = 0; i < BT_SOURCE_LATE_HIST_BINS && o < sizeof(hist) - 12; i++) {
        o += (size_t)snprintf(hist + o, sizeof(hist) - o, "%s%" PRIu32, i ? "," : "", st.late_hist[i]);
    }
    ESP_LOGI(TAG, "LATE hist(<=250,500,1k,2k,5k,10k,15k,>15k us)=[%s] real=%" PRIu64 " sil=%" PRIu64
                  " starts=%" PRIu32 " conn=%" PRIu32 "/%" PRIu32 " disc=%" PRIu32 " slip=%" PRId64 "us",
             hist, st.real_frames, st.silence_frames, st.stream_starts, st.connects, st.connect_attempts,
             st.disconnects, st.slip_us);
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
    char out[400];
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
                                  core == tskNO_AFFINITY ? '*' : (char)('0' + core), pct);
        }
    }
    for (UBaseType_t i = 0; i < n && i < MAX_TASKS; i++) {
        s_prev_rt[i].num = s_ts[i].xTaskNumber;
        s_prev_rt[i].rt = s_ts[i].ulRunTimeCounter;
    }
    s_prev_n = n < MAX_TASKS ? n : MAX_TASKS;
    s_prev_total = total;
    ESP_LOGI(TAG, "TASKS %% of one core, name/core:%s", out);
}

static void stats_task(void *arg)
{
    (void)arg;
    TickType_t last = xTaskGetTickCount();
    unsigned k = 0;
    tasks_line();
    for (;;) {
        vTaskDelayUntil(&last, pdMS_TO_TICKS(STATS_PERIOD_MS));
        stats_line();
        if (++k % TASKS_EVERY == 0) {
            tasks_line();
        }
    }
}

/* --- serial commands -------------------------------------------------------------------------- */

static void set_volume(int v)
{
    if (v < 0) {
        v = 0;
    } else if (v > 100) {
        v = 100;
    }
    esp_err_t err = bt_source_set_volume((uint8_t)v);
    if (err == ESP_OK) {
        audio_pipe_set_gain(s_pipe, AUDIO_PIPE_GAIN_UNITY);
        ESP_LOGI(TAG, "speaker volume %d %% requested", v);
    } else {
        /* no absolute volume: scale the PCM instead (square law, roughly even loudness steps) */
        uint32_t g = (uint32_t)((uint64_t)AUDIO_PIPE_GAIN_UNITY * (uint32_t)(v * v) / 10000u);
        audio_pipe_set_gain(s_pipe, g);
        ESP_LOGI(TAG, "absolute volume unavailable (%s): PCM gain %d %%", esp_err_to_name(err), v);
    }
}

static void command(char *line)
{
    char *arg = strchr(line, ' ');
    if (arg != NULL) {
        *arg++ = '\0';
        while (*arg == ' ') {
            arg++;
        }
    }
    ESP_LOGI(TAG, "command: %s%s%s", line, arg ? " " : "", arg ? arg : "");
    if (strcmp(line, "tone") == 0) {
        poc_gen_set_mode(POC_GEN_TONE);
    } else if (strcmp(line, "music") == 0) {
        poc_gen_set_mode(POC_GEN_MUSIC);
    } else if (strcmp(line, "silence") == 0) {
        poc_gen_set_mode(POC_GEN_SILENCE);
    } else if (strcmp(line, "start") == 0) {
        bt_source_stream_start();
    } else if (strcmp(line, "stop") == 0) {
        bt_source_stream_stop();
    } else if (strcmp(line, "codec") == 0 && arg != NULL) {
        if (strcmp(arg, "sbc") == 0) {
            bt_source_set_codec_pref(BT_SOURCE_CODEC_PREF_SBC);
        } else if (strcmp(arg, "aptx") == 0) {
            bt_source_set_codec_pref(BT_SOURCE_CODEC_PREF_APTX);
        } else if (strcmp(arg, "aptxhd") == 0) {
            bt_source_set_codec_pref(BT_SOURCE_CODEC_PREF_APTX_HD);
        } else {
            bt_source_set_codec_pref(BT_SOURCE_CODEC_PREF_AUTO);
        }
    } else if (strcmp(line, "vol") == 0 && arg != NULL) {
        set_volume(atoi(arg));
    } else if (strcmp(line, "scan") == 0) {
        bt_source_scan();
    } else if (strcmp(line, "unpair") == 0) {
        /* remove the pairing with the current speaker as well: the next
         * connection pairs anew, which needs the speaker in pairing mode */
        bt_source_stats_t st;
        bt_source_get_stats(&st, false);
        if (st.peer_valid) {
            esp_bd_addr_t a;
            memcpy(a, st.peer_addr, sizeof(a));
            esp_bt_gap_remove_bond_device(a);
        }
        bt_source_scan();
    } else if (strcmp(line, "pair") == 0) {
        bt_source_pairing_window(arg ? (uint32_t)atoi(arg) : 120);
    } else if (strcmp(line, "disc") == 0) {
        bt_source_disconnect();
    } else if (strcmp(line, "wifi") == 0 && arg != NULL) {
        boot_wifi_set_scanning(strcmp(arg, "on") == 0);
    } else if (strcmp(line, "coex") == 0 && arg != NULL) {
        /* test only: override the A2DP hint bt_source gives the coexistence
         * scheduler (it sets it again at the next stream start) */
        if (strcmp(arg, "on") == 0) {
            esp_coex_status_bit_clear(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_PAUSED);
            esp_coex_status_bit_set(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_STREAMING);
        } else {
            esp_coex_status_bit_clear(ESP_COEX_ST_TYPE_BT, ESP_COEX_BT_ST_A2DP_STREAMING);
        }
    } else if (strcmp(line, "target") == 0 && arg != NULL) {
        unsigned b[6];
        if (sscanf(arg, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
            uint8_t a[6];
            for (int i = 0; i < 6; i++) {
                a[i] = (uint8_t)b[i];
            }
            bt_source_set_target(a, NULL);
        }
    } else if (strcmp(line, "txpwr") == 0 && arg != NULL) {
        bt_source_link_cfg_t lc;
        bt_source_get_link_cfg(&lc);
        int lo = -1, hi = -1;
        if (sscanf(arg, "%d %d", &lo, &hi) == 2 || strcmp(arg, "default") == 0) {
            lc.tx_power_min = (int8_t)lo;
            lc.tx_power_max = (int8_t)hi;
            ESP_LOGI(TAG, "txpwr: %s", esp_err_to_name(bt_source_set_link_cfg(&lc)));
        }
    } else if (strcmp(line, "pkt") == 0 && arg != NULL) {
        bt_source_link_cfg_t lc;
        bt_source_get_link_cfg(&lc);
        lc.acl_pkt_types = (uint16_t)strtoul(arg, NULL, 16);
        ESP_LOGI(TAG, "pkt: %s", esp_err_to_name(bt_source_set_link_cfg(&lc)));
    } else if (strcmp(line, "afh") == 0 && arg != NULL) {
        bt_source_link_cfg_t lc;
        bt_source_get_link_cfg(&lc);
        unsigned lo = 1, hi = 0;
        if (strcmp(arg, "off") == 0 || sscanf(arg, "%u %u", &lo, &hi) == 2) {
            lc.afh_bad_first = (uint8_t)lo;
            lc.afh_bad_last = (uint8_t)hi;
            ESP_LOGI(TAG, "afh: %s", esp_err_to_name(bt_source_set_link_cfg(&lc)));
        }
    } else if (strcmp(line, "role") == 0 && arg != NULL) {
        bt_source_link_cfg_t lc;
        bt_source_get_link_cfg(&lc);
        lc.master = strcmp(arg, "master") == 0;
        bt_source_set_link_cfg(&lc);
    } else if (strcmp(line, "link") == 0) {
        bt_source_log_link();
#if CODEC_APTX_HD_ENABLED
    } else if (strcmp(line, "hdpkt") == 0 && arg != NULL) {
        ESP_LOGI(TAG, "aptX HD packet %u octets", codec_aptx_hd_set_packet_octets((uint16_t)atoi(arg)));
#endif
    } else if (strcmp(line, "quiet") == 0 && arg != NULL) {
        poc_logtap_set_quiet(strcmp(arg, "off") != 0);
    } else if (strcmp(line, "stats") == 0) {
        stats_line();
    } else if (strcmp(line, "tasks") == 0) {
        tasks_line();
    } else {
        ESP_LOGI(TAG, "commands: tone | music | silence | start | stop | codec aptxhd|aptx|sbc|auto | vol N | "
                      "scan | unpair | pair [s] | disc | wifi on|off | coex on|off | quiet on|off | stats | tasks | "
                      "target AA:BB:.. | txpwr MIN MAX|default | pkt HEX | afh FIRST LAST|off | link | hdpkt N");
    }
}

static void console_task(void *arg)
{
    (void)arg;
    char line[64];
    size_t n = 0;
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) {
            continue;
        }
        if (c == '\r' || c == '\n') {
            if (n > 0) {
                line[n] = '\0';
                command(line);
                n = 0;
            }
        } else if (n < sizeof(line) - 1 && c >= 0x20 && c < 0x7f) {
            line[n++] = (char)c;
        }
    }
}

static void console_start(void)
{
    /* RX only: the log keeps writing to the UART directly. */
    esp_err_t err = uart_driver_install(UART_NUM_0, 256, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "no serial commands: %s", esp_err_to_name(err));
        return;
    }
    xTaskCreatePinnedToCore(console_task, "poc_console", 3072, NULL, 2, NULL, 0);
}

void app_main(void)
{
    poc_logtap_start(true);
    mem_report_boot_info();
    mem_report_require_psram();
    mem_report_log("boot");

    nvs_init();

    ESP_ERROR_CHECK(boot_wifi_start(POC_WIFI_SCAN_AT_START));
    mem_report_log("wifi");

    s_pipe = audio_pipe_create(AUDIO_PIPE_FRAMES_FROM_MS(CONFIG_POC_PIPE_MS));
    if (s_pipe == NULL) {
        ESP_LOGE(TAG, "no memory for the audio pipe");
        abort();
    }

    bt_source_config_t cfg = BT_SOURCE_CONFIG_DEFAULT();
    cfg.event_cb = on_bt_event;
    cfg.pipe = s_pipe;
    ESP_ERROR_CHECK(bt_source_init(&cfg));
    mem_report_log("bt");

    poc_gen_start(s_pipe, POC_SIGNAL);
    bt_source_stream_start();

    console_start();
    xTaskCreatePinnedToCore(stats_task, "poc_stats", 4096, NULL, 2, NULL, 0);
    ESP_LOGI(TAG, "proof of concept running (pipe %d ms); type 'help' for commands", CONFIG_POC_PIPE_MS);
}
