/*
 * aptX and aptX HD encoder benchmark (gate G1).
 *
 * Encodes generated stereo audio (tones plus noise) in packet-sized pieces
 * on a task pinned to core 1, paced in real time like the stream task. Only
 * the encode call is timed, with the CPU cycle counter; generating the
 * audio is not counted. Codec cases, each with the firmware's packet size:
 *
 *   aptx        44.1 kHz, 16-bit (aptx16_encode), 165 codewords = 660 frames
 *               = 660 bytes, one packet per 15 ms
 *   aptxhd      44.1 kHz, 16-bit, 110 codewords = 440 frames = 660 bytes,
 *               one packet per 9.98 ms
 *   aptx48      48 kHz, 16-bit, 168 codewords = 672 frames = 672 bytes, one
 *               packet per 14 ms
 *   aptxhd48s24 48 kHz, 24-bit samples in int32_t (aptx24_encode, the
 *               bridge's 24-bit pipe format), 110 codewords = 440 frames
 *               = 660 bytes, one packet per 9.17 ms
 *
 * Packets are paced at the nearest tick; the figures are per audio second,
 * so the rate of the case is what makes them comparable with the stream.
 * The 24-bit signal is the 16-bit one with a noise low byte, so the
 * encoder sees full 24-bit samples.
 *
 * Phase A runs both cases with both radios off. Phase B starts Wi-Fi
 * (station, scanning back to back) and Bluetooth Classic (Bluedroid, inquiry
 * back to back) and runs both again. Each run prints one "RESULT" line, with
 * codec= naming the case:
 *
 *   us_per_s   CPU microseconds spent encoding per second of audio
 *   core_pct   the same as a percentage of one core
 *   mean_us    mean encode time of one packet
 *   worst_us   longest single packet encode (includes any interrupt or
 *              preemption that hit the call, so it bounds the jitter the
 *              stream task will see from encoding)
 *   stack_hwm  bench task stack never used, bytes
 *
 * Built with BENCH_PROFILE (fast encoder only), each phase also prints a
 * "PROFILE" line: CPU cycles per codeword spent in the QMF analysis, the
 * quantiser and the inverse quantiser / predictor, and the rest (sync,
 * packing, call overhead), from cycle counter reads inside the encoder.
 */
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "aptx16.h"
#if APTX_FAST_PROFILE
#include "aptx_enc_fast.h"
#endif
#include "esp_a2dp_api.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_cpu.h"
#include "esp_event.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "bench";

#define PHASE_SECONDS    30
#define BENCH_STACK      4096

typedef struct {
    const char *name;
    int hd;                       /* aptx_init() argument */
    unsigned codewords;           /* per packet */
    unsigned codeword_bytes;
    unsigned period_ms;           /* pacing only, nearest tick of the nominal interval */
    uint32_t rate_hz;
    unsigned bits;                /* 16: aptx16_encode; 24: aptx24_encode */
} bench_case_t;

static const bench_case_t s_cases[] = {
    { "aptx", 0, 165, APTX16_CODEWORD_BYTES, 15, 44100, 16 },
    { "aptxhd", 1, 110, APTX16_HD_CODEWORD_BYTES, 10, 44100, 16 },
    { "aptx48", 0, 168, APTX16_CODEWORD_BYTES, 14, 48000, 16 },
    { "aptxhd48s24", 1, 110, APTX16_HD_CODEWORD_BYTES, 9, 48000, 24 },
};

#define MAX_FRAMES       (168 * APTX16_FRAMES_PER_CODEWORD)
#define MAX_BYTES        672

/* Printed in every result line; the firmware has one board configuration. */
#define BOARD_NAME "wrover"

#define SINE_BITS 10
#define SINE_LEN  (1 << SINE_BITS)

static int16_t s_sine[SINE_LEN];
static int16_t s_pcm[MAX_FRAMES * 2];
static int32_t s_pcm24[MAX_FRAMES * 2];
static uint8_t s_out[MAX_BYTES];

/* ---- test signal --------------------------------------------------------- */

typedef struct {
    uint32_t phase[4];
    uint32_t step[4];
    uint32_t noise;
} siggen_t;

static uint32_t step_for(float hz, uint32_t rate)
{
    return (uint32_t)(hz / rate * 4294967296.0);
}

static void siggen_init(siggen_t *g, uint32_t rate)
{
    for (int i = 0; i < SINE_LEN; i++) {
        s_sine[i] = (int16_t)lrintf(32767.0f * sinf(2.0f * (float)M_PI * i / SINE_LEN));
    }
    memset(g, 0, sizeof(*g));
    g->step[0] = step_for(440.0f, rate);     /* left */
    g->step[1] = step_for(3150.0f, rate);    /* left */
    g->step[2] = step_for(997.0f, rate);     /* right */
    g->step[3] = step_for(11025.5f, rate);   /* right */
    g->noise = 0x12345678u;
}

static inline int16_t sine_at(uint32_t phase)
{
    return s_sine[phase >> (32 - SINE_BITS)];
}

static inline int32_t noise_next(siggen_t *g)
{
    g->noise = g->noise * 1664525u + 1013904223u;
    return (int32_t)(g->noise >> 16) - 32768;
}

/* Each channel: two tones at about -10 dBFS and white noise at about -20 dBFS. */
static void siggen_fill(siggen_t *g, int16_t *pcm, size_t frames)
{
    for (size_t i = 0; i < frames; i++) {
        int32_t l = sine_at(g->phase[0]) / 3 + sine_at(g->phase[1]) / 3 + noise_next(g) / 10;
        int32_t r = sine_at(g->phase[2]) / 3 + sine_at(g->phase[3]) / 3 + noise_next(g) / 10;
        for (int k = 0; k < 4; k++) {
            g->phase[k] += g->step[k];
        }
        pcm[2 * i] = (int16_t)(l > 32767 ? 32767 : l < -32768 ? -32768 : l);
        pcm[2 * i + 1] = (int16_t)(r > 32767 ? 32767 : r < -32768 ? -32768 : r);
    }
}

/* The 16-bit signal widened to 24 bits with a noise low byte. */
static void siggen_fill24(siggen_t *g, int32_t *pcm, size_t frames)
{
    siggen_fill(g, s_pcm, frames);
    for (size_t i = 0; i < 2 * frames; i++) {
        pcm[i] = (int32_t)s_pcm[i] * 256 + (int32_t)((uint32_t)noise_next(g) & 0xFF);
        if (pcm[i] > 0x7FFFFF) {
            pcm[i] = 0x7FFFFF;
        }
    }
}

/* ---- benchmark task -------------------------------------------------------- */

typedef struct {
    const char *phase;
    const bench_case_t *c;
    TaskHandle_t notify;
} bench_job_t;

static void bench_task(void *arg)
{
    bench_job_t *job = arg;
    const bench_case_t *c = job->c;
    const unsigned packet_frames = c->codewords * APTX16_FRAMES_PER_CODEWORD;
    const unsigned packet_bytes = c->codewords * c->codeword_bytes;
    siggen_t gen;
    siggen_init(&gen, c->rate_hz);

    struct aptx_context *ctx = aptx_init(c->hd);
    if (ctx == NULL) {
        ESP_LOGE(TAG, "aptx_init failed");
        abort();
    }

    const uint32_t packets = (uint32_t)(((uint64_t)PHASE_SECONDS * c->rate_hz + packet_frames - 1) / packet_frames);
    uint64_t total_cycles = 0;
    uint32_t worst_cycles = 0;
    size_t bytes = 0;

#if APTX_FAST_PROFILE
    memset(aptx_fast_profile, 0, sizeof(aptx_fast_profile));
#endif

    TickType_t wake = xTaskGetTickCount();
    for (uint32_t p = 0; p < packets; p++) {
        size_t n;
        uint32_t t0, dt;
        if (c->bits == 24) {
            siggen_fill24(&gen, s_pcm24, packet_frames);
            t0 = esp_cpu_get_cycle_count();
            n = aptx24_encode(ctx, s_pcm24, packet_frames, s_out, sizeof s_out);
            dt = esp_cpu_get_cycle_count() - t0;
        } else {
            siggen_fill(&gen, s_pcm, packet_frames);
            t0 = esp_cpu_get_cycle_count();
            n = aptx16_encode(ctx, s_pcm, packet_frames, s_out, sizeof s_out);
            dt = esp_cpu_get_cycle_count() - t0;
        }
        if (n != packet_bytes) {
            ESP_LOGE(TAG, "encode returned %u bytes", (unsigned)n);
            abort();
        }
        bytes += n;
        total_cycles += dt;
        if (dt > worst_cycles) {
            worst_cycles = dt;
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(c->period_ms));
    }

    const double mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    const double audio_s = (double)packets * packet_frames / c->rate_hz;
    const double us_per_s = (double)total_cycles / mhz / audio_s;
    printf("RESULT phase=%s codec=%s rate=%" PRIu32 " bits=%u board=%s %s cpu=%dMHz ctx=%s packets=%" PRIu32
           " bytes=%u us_per_s=%.0f core_pct=%.2f mean_us=%.1f worst_us=%.1f stack_hwm=%u\n",
           job->phase, c->name, c->rate_hz, c->bits, BOARD_NAME, BENCH_VARIANT, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
           esp_ptr_internal(ctx) ? "internal" : "external", packets, (unsigned)bytes, us_per_s,
           us_per_s / 1e4, (double)total_cycles / mhz / packets, worst_cycles / mhz,
           (unsigned)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)));

#if APTX_FAST_PROFILE
    {
        const double cw = (double)packets * c->codewords;
        const double qmf = aptx_fast_profile[APTX_FAST_PROFILE_QMF] / cw;
        const double quant = aptx_fast_profile[APTX_FAST_PROFILE_QUANTIZE] / cw;
        const double pred = aptx_fast_profile[APTX_FAST_PROFILE_PREDICTION] / cw;
        const double all = (double)total_cycles / cw;
        printf("PROFILE phase=%s codec=%s cycles_per_codeword=%.0f qmf=%.0f quantize=%.0f prediction=%.0f other=%.0f\n",
               job->phase, c->name, all, qmf, quant, pred, all - qmf - quant - pred);
    }
#endif

    aptx_finish(ctx);
    xTaskNotifyGive(job->notify);
    vTaskDelete(NULL);
}

static void run_phase(const char *phase)
{
    for (size_t i = 0; i < sizeof(s_cases) / sizeof(s_cases[0]); i++) {
        bench_job_t job = { .phase = phase, .c = &s_cases[i], .notify = xTaskGetCurrentTaskHandle() };
        ESP_LOGI(TAG, "phase %s, %s: %d s of audio", phase, s_cases[i].name, PHASE_SECONDS);
        xTaskCreatePinnedToCore(bench_task, "aptx_bench", BENCH_STACK, &job, configMAX_PRIORITIES - 3, NULL, 1);
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}

/* ---- radio load ------------------------------------------------------------ */

static volatile uint32_t s_wifi_scans;
static volatile uint32_t s_bt_inquiries;

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_SCAN_DONE) {
        if (id == WIFI_EVENT_SCAN_DONE) {
            esp_wifi_clear_ap_list();
            s_wifi_scans++;
        }
        esp_wifi_scan_start(NULL, false);
    }
}

static void on_gap(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT &&
        param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
        s_bt_inquiries++;
        esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 5, 0);
    }
}

static void radios_start(void)
{
    /*
     * The benchmark shares the firmware's partition table, so the NVS
     * partition holds the firmware's settings, pairings and bonds. Never
     * erase it here: an unusable NVS stops the benchmark instead.
     */
    ESP_ERROR_CHECK(nvs_flash_init());

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t ccfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&ccfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bluedroid_config_t bcfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bcfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());
    ESP_ERROR_CHECK(esp_a2d_source_init());
    ESP_ERROR_CHECK(esp_bt_gap_register_callback(on_gap));
    ESP_ERROR_CHECK(esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 5, 0));
}

static void print_task_stats(void)
{
    static char buf[2048];
    vTaskGetRunTimeStats(buf);
    printf("Run-time stats since boot (task, time us, %% of total over both cores):\n%s", buf);
}

void app_main(void)
{
    ESP_LOGI(TAG, "aptX / aptX HD encoder benchmark, %s, %d MHz", BENCH_VARIANT, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    ESP_LOGI(TAG, "aptx16_encode at %p (%s)", (void *)aptx16_encode,
             esp_ptr_in_iram((void *)aptx16_encode) ? "IRAM" : "flash");

    run_phase("A_radios_off");

    radios_start();
    vTaskDelay(pdMS_TO_TICKS(2000));
    run_phase("B_wifi_scan_bt_inquiry");
    printf("radio activity during B: %" PRIu32 " Wi-Fi scans, %" PRIu32 " BT inquiries completed\n",
           s_wifi_scans, s_bt_inquiries);
    print_task_stats();
    printf("internal heap free %u, min %u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    printf("BENCH DONE\n");
}
