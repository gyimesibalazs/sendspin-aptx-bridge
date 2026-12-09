/*
 * Asynchronous log output.
 *
 * The console is a UART at 115200 baud: one log line takes several
 * milliseconds to transmit, and with the default output the task that logs
 * waits for that. Lines logged by the Bluetooth stack's tasks or by the
 * stream task then hold up the audio link (a stack task that cannot process
 * completed packets keeps the link congested; a late stream task misses its
 * packet deadline), and lines logged by the Wi-Fi and network tasks slow
 * down the delivery of audio and of time-sync replies.
 *
 * Here the log hook formats the line into a ring buffer (in PSRAM when
 * there is PSRAM) and returns; a low-priority task writes the buffer to the
 * console. When the ring is full the line is dropped and counted, and the
 * count is printed once there is room again; a task is never held up by
 * the console. Lines from interrupt context and before the scheduler runs
 * go straight to the previous output function.
 *
 * Console replies (printf) and the prompt do not pass through here; they
 * may interleave with buffered log lines.
 */

#include <stdarg.h>
#include <stdio.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"

#include "app_log.h"

#define RING_PSRAM     16384
#define RING_INTERNAL  4096
#define TASK_STACK     2560
#define TASK_PRIO      1

static RingbufHandle_t s_ring;
static vprintf_like_t s_prev;
static volatile uint32_t s_dropped;
static volatile bool s_async = true;

static int hook(const char *fmt, va_list ap)
{
    if (!s_async || xPortInIsrContext() || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return s_prev(fmt, ap);
    }
    va_list cp;
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n <= 0) {
        return n;
    }
    void *item = NULL;
    if (xRingbufferSendAcquire(s_ring, &item, (size_t)n + 1, 0) != pdTRUE || item == NULL) {
        s_dropped++;
        return n;
    }
    vsnprintf(item, (size_t)n + 1, fmt, ap);
    xRingbufferSendComplete(s_ring, item);
    return n;
}

static void writer_task(void *arg)
{
    (void)arg;
    uint32_t reported = 0;
    for (;;) {
        size_t len = 0;
        char *line = xRingbufferReceive(s_ring, &len, portMAX_DELAY);
        if (line == NULL) {
            continue;
        }
        fwrite(line, 1, len - 1, stdout);
        vRingbufferReturnItem(s_ring, line);
        uint32_t d = s_dropped;
        if (d != reported) {
            printf("W log: %lu lines dropped (console too slow)\n", (unsigned long)(d - reported));
            reported = d;
        }
        fflush(stdout);
    }
}

void app_log_start(void)
{
    if (s_ring != NULL) {
        return;
    }
    bool psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) > 0;
    s_ring = psram ? xRingbufferCreateWithCaps(RING_PSRAM, RINGBUF_TYPE_NOSPLIT, MALLOC_CAP_SPIRAM)
                   : xRingbufferCreate(RING_INTERNAL, RINGBUF_TYPE_NOSPLIT);
    if (s_ring == NULL) {
        return;
    }
    if (xTaskCreatePinnedToCore(writer_task, "log", TASK_STACK, NULL, TASK_PRIO, NULL, tskNO_AFFINITY) != pdPASS) {
        vRingbufferDelete(s_ring);
        s_ring = NULL;
        return;
    }
    s_prev = esp_log_set_vprintf(hook);
}

uint32_t app_log_dropped(void)
{
    return s_dropped;
}

void app_log_set_async(bool on)
{
    s_async = on;
}

bool app_log_async(void)
{
    return s_ring != NULL && s_async;
}
