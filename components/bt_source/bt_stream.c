/*
 * Stream task: one encoded packet per deadline.
 *
 * External codec mode leaves all pacing to the application: the stack sends
 * every buffer at once. The task keeps absolute deadlines on the esp_timer
 * clock, advanced by the codec's packet plan (codec_plan_next() carries its
 * rounding remainder, so the long-run rate is exactly the stream's rate).
 *
 * PCM comes from the pipe in its own format. 24-bit samples go to the
 * encoder unchanged when the codec carries them (aptX HD, encode_s24);
 * for any other codec they are reduced to 16 bits in the PCM buffer first
 * (codec_pcm_s24_to_s16(): rounded, not dithered). A pipe at another rate
 * than the negotiated configuration is not read at all (silence is sent):
 * its audio would play at the wrong speed. bt_source keeps the two equal.
 *
 * Each packet is prepared (PCM read, encoded, put in a stack buffer) right
 * after the previous one was sent, and sent when its deadline comes. Sending
 * happens at the deadline itself, independent of how long the encoder takes,
 * as long as preparing a packet takes less than one packet interval.
 *
 * Waiting: an esp_timer one-shot at the deadline notifies the task. Nothing
 * busy-waits, so the idle task of this core keeps running and its watchdog
 * stays fed. The timer callback normally runs in the esp_timer task, which
 * sits on core 0 below the Wi-Fi and Bluetooth controller tasks; while those
 * are busy the wake-up is delayed by as long as they run. With
 * CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD a second timer dispatched
 * from the timer interrupt is available (bt_source_set_timer_isr()), which
 * only interrupt-masked sections can delay.
 *
 * Instrumentation: per statistics window the maxima of the timer callback's
 * lateness and of each part of the work (pipe read, encode, buffer
 * allocation, send), so a late or slow packet can be attributed.
 *
 * Lateness: a wake-up after the deadline is counted (histogram, maximum).
 * When it is so late that catching up would mean sending a run of packets
 * back to back, the deadline base is moved to now instead: such a run
 * overflows the stack's queue and the speaker's buffer, and both drop
 * packets without notice. The speaker hears one gap rather than repeated
 * losses, and the progress timeline moves with the new base.
 *
 * A packet the stack refuses with ESP_FAIL (its queue is full) is dropped and
 * counted; the schedule is never stretched to wait for room.
 */

#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bt_source_priv.h"

static const char *TAG = "bt_stream";

/* Beyond this lateness the deadline base is moved instead of catching up. */
#define RESYNC_US        50000
#define STACK_SIZE       4096
#define NOTIFY_TIMER     (1u << 0)
#define NOTIFY_CMD       (1u << 1)

const uint32_t bt_source_late_hist_edges_us[BT_SOURCE_LATE_HIST_BINS - 1] = {
    250, 500, 1000, 2000, 5000, 10000, 15000,
};

enum { CMD_NONE = 0, CMD_START, CMD_STOP };

typedef struct {
    esp_a2d_audio_buff_t *buf;  /* NULL: nothing to send for this slot */
    uint32_t frames;            /* PCM frames the slot covers */
    uint32_t real;              /* of which read from the pipe */
    uint32_t inc_us;            /* slot duration */
} pkt_t;

static struct {
    TaskHandle_t task;
    esp_timer_handle_t timer;      /* dispatched by the esp_timer task */
    esp_timer_handle_t timer_isr;  /* dispatched from the interrupt, or NULL */
    esp_timer_handle_t armed;      /* the one started last */
    volatile bool use_isr;
    volatile int64_t fired_us;     /* when a timer callback last ran */
    SemaphoreHandle_t stopped;
    portMUX_TYPE lock;

    int cmd;                       /* under lock */
    bt_stream_params_t params;     /* written by bt_stream_start() before CMD_START */
    volatile bool running;
    volatile bool stalled;

    audio_pipe_t *pipe;            /* under lock */
    bt_source_progress_cb_t progress_cb;
    void *progress_ctx;

    void *pcm;
    size_t pcm_cap_bytes;
    audio_pipe_t *run_pipe;        /* pipe of the running stream, or NULL (silence) */
    unsigned run_bits;             /* its sample width, 16 or 24 */
    uint32_t rtp_ts;

    bt_source_progress_t progress; /* under lock */
    bt_source_stats_t st;          /* stream fields only, under lock */
    uint64_t win_work_sum;
    uint64_t win_enc_sum;
} s = {
    .lock = portMUX_INITIALIZER_UNLOCKED,
};

static void on_timer(void *arg)
{
    (void)arg;
    s.fired_us = esp_timer_get_time();
    xTaskNotify(s.task, NOTIFY_TIMER, eSetBits);
}

#if CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD
static void IRAM_ATTR on_timer_isr(void *arg)
{
    (void)arg;
    s.fired_us = esp_timer_get_time();
    BaseType_t woken = pdFALSE;
    xTaskNotifyFromISR(s.task, NOTIFY_TIMER, eSetBits, &woken);
    if (woken == pdTRUE) {
        esp_timer_isr_dispatch_need_yield();
    }
}
#endif

static int peek_cmd(void)
{
    portENTER_CRITICAL(&s.lock);
    int c = s.cmd;
    portEXIT_CRITICAL(&s.lock);
    return c;
}

static int take_cmd(void)
{
    portENTER_CRITICAL(&s.lock);
    int c = s.cmd;
    s.cmd = CMD_NONE;
    portEXIT_CRITICAL(&s.lock);
    return c;
}

static void post_cmd(int c)
{
    portENTER_CRITICAL(&s.lock);
    s.cmd = c;
    portEXIT_CRITICAL(&s.lock);
    xTaskNotify(s.task, NOTIFY_CMD, eSetBits);
}

/* Sleep until `deadline`; false if a command arrived first. */
static bool wait_until(int64_t deadline)
{
    for (;;) {
        if (peek_cmd() != CMD_NONE) {
            return false;
        }
        int64_t now = esp_timer_get_time();
        if (now >= deadline) {
            return true;
        }
        if (s.armed != NULL) {
            esp_timer_stop(s.armed);
        }
        s.armed = (s.use_isr && s.timer_isr != NULL) ? s.timer_isr : s.timer;
        s.fired_us = 0;
        esp_timer_start_once(s.armed, (uint64_t)(deadline - now));
        uint32_t bits;
        /* The timeout only guards against a lost notification. */
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(100));
    }
}

typedef struct {
    uint32_t read_us, enc_us, alloc_us;
} prep_times_t;

static void prepare(bt_stream_params_t *p, pkt_t *pkt, prep_times_t *tm)
{
    pkt->frames = codec_plan_next(&p->plan, &pkt->inc_us);
    pkt->buf = NULL;
    *tm = (prep_times_t){ 0 };
    int64_t t0 = esp_timer_get_time();

    audio_pipe_t *pipe = s.run_pipe;
    if (pipe != NULL) {
        pkt->real = (uint32_t)audio_pipe_read(pipe, s.pcm, pkt->frames);
    } else {
        memset(s.pcm, 0, (size_t)pkt->frames * audio_pipe_frame_bytes_for(s.run_bits));
        pkt->real = 0;
    }

    uint32_t ts = s.rtp_ts;
    s.rtp_ts += pkt->frames;

    int64_t t1 = esp_timer_get_time();
    tm->read_us = (uint32_t)(t1 - t0);
    esp_a2d_audio_buff_t *buf = esp_a2d_audio_buff_alloc(p->plan.max_payload);
    int64_t t2 = esp_timer_get_time();
    tm->alloc_us = (uint32_t)(t2 - t1);
    if (buf == NULL) {
        portENTER_CRITICAL(&s.lock);
        s.st.alloc_fail++;
        portEXIT_CRITICAL(&s.lock);
        return;
    }
    uint32_t consumed = 0;
    uint16_t nf = 0;
    int n;
    if (s.run_bits == 24 && p->ops->encode_s24 != NULL) {
        n = p->ops->encode_s24(p->enc, (const int32_t *)s.pcm, pkt->frames, buf->data, buf->buff_size, &consumed,
                               &nf);
    } else {
        if (s.run_bits == 24) {
            codec_pcm_s24_to_s16(s.pcm, (size_t)pkt->frames * AUDIO_PIPE_CHANNELS);
        }
        n = p->ops->encode(p->enc, (const int16_t *)s.pcm, pkt->frames, buf->data, buf->buff_size, &consumed, &nf);
    }
    tm->enc_us = (uint32_t)(esp_timer_get_time() - t2);
    if (n <= 0 || consumed != pkt->frames) {
        esp_a2d_audio_buff_free(buf);
        portENTER_CRITICAL(&s.lock);
        s.st.encode_fail++;
        portEXIT_CRITICAL(&s.lock);
        return;
    }
    buf->data_len = (uint16_t)n;
    buf->number_frame = nf;
    buf->timestamp = ts;
    pkt->buf = buf;
}

static unsigned late_bin(int64_t late_us)
{
    unsigned i = 0;
    while (i < BT_SOURCE_LATE_HIST_BINS - 1 && late_us > (int64_t)bt_source_late_hist_edges_us[i]) {
        i++;
    }
    return i;
}

static void run_stream(void)
{
    bt_stream_params_t p = s.params;

    /* The pipe is only replaced while no stream runs (bt_source stops it first). */
    portENTER_CRITICAL(&s.lock);
    audio_pipe_t *pipe = s.pipe;
    portEXIT_CRITICAL(&s.lock);
    s.run_pipe = pipe;
    s.run_bits = pipe != NULL ? audio_pipe_bits(pipe) : 16;
    if (pipe != NULL && audio_pipe_rate(pipe) != p.plan.rate_hz) {
        ESP_LOGE(TAG, "pipe at %u Hz, link at %u Hz: sending silence", (unsigned)audio_pipe_rate(pipe),
                 (unsigned)p.plan.rate_hz);
        s.run_pipe = NULL;
    }

    size_t need = (size_t)p.plan.max_frames * audio_pipe_frame_bytes_for(s.run_bits);
    if (s.pcm_cap_bytes < need) {
        heap_caps_free(s.pcm);
        s.pcm_cap_bytes = 0;
        s.pcm = heap_caps_malloc(need, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s.pcm == NULL) {
            ESP_LOGE(TAG, "no memory for the PCM buffer (%u frames)", p.plan.max_frames);
            s.stalled = true;
            return;
        }
        s.pcm_cap_bytes = need;
    }

    p.ops->reset(p.enc);
    codec_plan_restart(&p.plan);
    s.rtp_ts = 0;
    s.stalled = false;

    portENTER_CRITICAL(&s.lock);
    s.st.stream_starts++;
    s.progress.stream_id++;
    s.progress.real_frames = 0;
    s.progress.silence_frames = 0;
    s.progress.real_end_us = 0;
    s.progress.end_us = 0;
    portEXIT_CRITICAL(&s.lock);

    ESP_LOGI(TAG, "stream started: %s, %u Hz, %u-bit samples to the encoder, %u frames per packet, %u octets max",
             p.ops->name, (unsigned)p.plan.rate_hz, bt_stream_enc_bits(p.ops, s.run_bits), p.plan.pattern[0],
             p.plan.max_payload);

    pkt_t pkt;
    prep_times_t tm;
    prepare(&p, &pkt, &tm);
    int64_t deadline = esp_timer_get_time() + 1000;

    for (;;) {
        if (!wait_until(deadline)) {
            break;
        }
        int64_t wake = esp_timer_get_time();
        int64_t late = wake - deadline;
        int64_t fired = s.fired_us;
        int64_t timer_late = fired != 0 ? fired - deadline : late;
        bool resync = false;
        if (late > RESYNC_US) {
            resync = true;
            deadline = wake;
        }

        esp_err_t err = ESP_OK;
        int64_t ts0 = esp_timer_get_time();
        if (pkt.buf != NULL) {
            err = esp_a2d_source_audio_data_send(p.conn, pkt.buf);
            if (err != ESP_OK) {
                esp_a2d_audio_buff_free(pkt.buf);
            }
            pkt.buf = NULL;
        }
        uint32_t send_us = (uint32_t)(esp_timer_get_time() - ts0);

        int64_t end = deadline + pkt.inc_us;
        int64_t real_end = 0;
        if (pkt.real > 0) {
            real_end = deadline + (int64_t)(((uint64_t)pkt.real * 1000000u + p.plan.rate_hz / 2) /
                                            p.plan.rate_hz);
        }

        portENTER_CRITICAL(&s.lock);
        if (err == ESP_OK) {
            s.st.packets_sent++;
        } else if (err == ESP_FAIL) {
            s.st.send_fail_full++;
        } else {
            s.st.send_fail_other++;
        }
        s.st.late_hist[late_bin(late)]++;
        if (late > (int64_t)BT_SOURCE_LATE_US) {
            s.st.late++;
        }
        if (late > (int64_t)s.st.win_late_max_us) {
            s.st.win_late_max_us = late > UINT32_MAX ? UINT32_MAX : (uint32_t)late;
            s.st.win_late_max_at_us = deadline;
        }
        if (timer_late > (int64_t)s.st.win_timer_late_max_us) {
            s.st.win_timer_late_max_us = timer_late > UINT32_MAX ? UINT32_MAX : (uint32_t)timer_late;
        }
        if (send_us > s.st.win_send_max_us) {
            s.st.win_send_max_us = send_us;
        }
        if (resync) {
            s.st.resyncs++;
            s.st.slip_us += late;
        }
        s.st.real_frames += pkt.real;
        s.st.silence_frames += pkt.frames - pkt.real;
        s.progress.real_frames += pkt.real;
        s.progress.silence_frames += pkt.frames - pkt.real;
        s.progress.end_us = end;
        if (pkt.real > 0) {
            s.progress.real_end_us = real_end;
        }
        bt_source_progress_cb_t cb = s.progress_cb;
        void *cb_ctx = s.progress_ctx;
        portEXIT_CRITICAL(&s.lock);

        if (cb != NULL && pkt.real > 0) {
            cb(pkt.real, real_end, cb_ctx);
        }

        if (err == ESP_ERR_INVALID_STATE) {
            /* The stack has no started stream any more (suspend or disconnect under way). */
            ESP_LOGW(TAG, "stack refused the stream (%s); waiting for the manager", esp_err_to_name(err));
            s.stalled = true;
            break;
        }

        deadline = end;
        prepare(&p, &pkt, &tm);

        uint32_t work = (uint32_t)(esp_timer_get_time() - wake);
        portENTER_CRITICAL(&s.lock);
        if (work > s.st.win_work_max_us) {
            s.st.win_work_max_us = work;
        }
        s.win_work_sum += work;
        s.st.win_packets++;
        if (tm.read_us > s.st.win_read_max_us) {
            s.st.win_read_max_us = tm.read_us;
        }
        if (tm.alloc_us > s.st.win_alloc_max_us) {
            s.st.win_alloc_max_us = tm.alloc_us;
        }
        if (tm.enc_us > s.st.win_enc_max_us) {
            s.st.win_enc_max_us = tm.enc_us;
        }
        s.win_enc_sum += tm.enc_us;
        portEXIT_CRITICAL(&s.lock);
    }

    if (pkt.buf != NULL) {
        esp_a2d_audio_buff_free(pkt.buf);
    }
    if (s.armed != NULL) {
        esp_timer_stop(s.armed);
    }
    ESP_LOGI(TAG, "stream stopped");
}

unsigned bt_stream_enc_bits(const codec_ops_t *ops, unsigned pipe_bits)
{
    return (pipe_bits == 24 && ops != NULL && ops->encode_s24 != NULL) ? 24 : 16;
}

static void stream_task(void *arg)
{
    (void)arg;
    for (;;) {
        int c = take_cmd();
        if (c == CMD_NONE) {
            uint32_t bits;
            xTaskNotifyWait(0, UINT32_MAX, &bits, portMAX_DELAY);
            continue;
        }
        if (c == CMD_START) {
            s.running = true;
            run_stream();
            s.running = false;
        } else if (c == CMD_STOP) {
            s.stalled = false;
            xSemaphoreGive(s.stopped);
        }
    }
}

esp_err_t bt_stream_init(int core, unsigned priority)
{
    s.stopped = xSemaphoreCreateBinary();
    if (s.stopped == NULL) {
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t targs = {
        .callback = on_timer,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "bt_stream",
        .skip_unhandled_events = true,
    };
    esp_err_t err = esp_timer_create(&targs, &s.timer);
    if (err != ESP_OK) {
        return err;
    }
#if CONFIG_ESP_TIMER_SUPPORTS_ISR_DISPATCH_METHOD
    const esp_timer_create_args_t iargs = {
        .callback = on_timer_isr,
        .dispatch_method = ESP_TIMER_ISR,
        .name = "bt_stream_isr",
        .skip_unhandled_events = true,
    };
    err = esp_timer_create(&iargs, &s.timer_isr);
    if (err != ESP_OK) {
        return err;
    }
    s.use_isr = true;
#endif
    if (xTaskCreatePinnedToCore(stream_task, "bt_stream", STACK_SIZE, NULL, priority, &s.task, core) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void bt_stream_start(const bt_stream_params_t *p)
{
    s.params = *p;
    post_cmd(CMD_START);
}

void bt_stream_stop(void)
{
    post_cmd(CMD_STOP);
    if (xSemaphoreTake(s.stopped, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGE(TAG, "stream task did not stop");
    }
}

bool bt_stream_running(void)
{
    return s.running && !s.stalled;
}

bool bt_stream_stalled(void)
{
    return s.stalled;
}

void bt_stream_set_pipe(audio_pipe_t *pipe)
{
    portENTER_CRITICAL(&s.lock);
    s.pipe = pipe;
    portEXIT_CRITICAL(&s.lock);
}

void bt_stream_set_progress_cb(bt_source_progress_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s.lock);
    s.progress_cb = cb;
    s.progress_ctx = ctx;
    portEXIT_CRITICAL(&s.lock);
}

void bt_stream_get_progress(bt_source_progress_t *p)
{
    portENTER_CRITICAL(&s.lock);
    *p = s.progress;
    portEXIT_CRITICAL(&s.lock);
}

void bt_stream_get_stats(bt_source_stats_t *st, bool reset_window)
{
    portENTER_CRITICAL(&s.lock);
    st->packets_sent = s.st.packets_sent;
    st->send_fail_full = s.st.send_fail_full;
    st->send_fail_other = s.st.send_fail_other;
    st->alloc_fail = s.st.alloc_fail;
    st->encode_fail = s.st.encode_fail;
    st->late = s.st.late;
    st->resyncs = s.st.resyncs;
    st->slip_us = s.st.slip_us;
    memcpy(st->late_hist, s.st.late_hist, sizeof(st->late_hist));
    st->real_frames = s.st.real_frames;
    st->silence_frames = s.st.silence_frames;
    st->stream_starts = s.st.stream_starts;
    st->win_late_max_us = s.st.win_late_max_us;
    st->win_late_max_at_us = s.st.win_late_max_at_us;
    st->win_work_max_us = s.st.win_work_max_us;
    st->win_work_avg_us = s.st.win_packets ? (uint32_t)(s.win_work_sum / s.st.win_packets) : 0;
    st->win_packets = s.st.win_packets;
    st->win_timer_late_max_us = s.st.win_timer_late_max_us;
    st->win_read_max_us = s.st.win_read_max_us;
    st->win_enc_max_us = s.st.win_enc_max_us;
    st->win_enc_avg_us = s.st.win_packets ? (uint32_t)(s.win_enc_sum / s.st.win_packets) : 0;
    st->win_alloc_max_us = s.st.win_alloc_max_us;
    st->win_send_max_us = s.st.win_send_max_us;
    if (reset_window) {
        s.st.win_timer_late_max_us = 0;
        s.st.win_read_max_us = 0;
        s.st.win_enc_max_us = 0;
        s.st.win_alloc_max_us = 0;
        s.st.win_send_max_us = 0;
        s.win_enc_sum = 0;
        s.st.win_late_max_us = 0;
        s.st.win_late_max_at_us = 0;
        s.st.win_work_max_us = 0;
        s.st.win_packets = 0;
        s.win_work_sum = 0;
    }
    portEXIT_CRITICAL(&s.lock);
    st->stack_free_min = s.task != NULL ? (uint32_t)uxTaskGetStackHighWaterMark(s.task) : 0;
}

void bt_source_set_timer_isr(bool isr)
{
    s.use_isr = isr;
}

bool bt_source_timer_isr(void)
{
    return s.use_isr && s.timer_isr != NULL;
}
