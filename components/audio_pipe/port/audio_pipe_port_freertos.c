/*
 * audio_pipe platform layer for ESP-IDF / FreeRTOS.
 */

#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "audio_pipe_port.h"

/*
 * The lock guards only index and counter updates (the ring copies happen
 * outside it), so it is a spinlock: a holder cannot be preempted, and the
 * stream task never waits behind a lower-priority writer or statistics
 * reader that a busy core has descheduled while it held a mutex.
 */
struct ap_port {
    portMUX_TYPE mux;
    SemaphoreHandle_t space;
};

ap_port_t *ap_port_create(void)
{
    ap_port_t *port = calloc(1, sizeof(*port));
    if (port == NULL) {
        return NULL;
    }
    portMUX_INITIALIZE(&port->mux);
    port->space = xSemaphoreCreateBinary();
    if (port->space == NULL) {
        ap_port_destroy(port);
        return NULL;
    }
    return port;
}

void ap_port_destroy(ap_port_t *port)
{
    if (port == NULL) {
        return;
    }
    if (port->space != NULL) {
        vSemaphoreDelete(port->space);
    }
    free(port);
}

void ap_port_lock(ap_port_t *port)
{
    portENTER_CRITICAL(&port->mux);
}

void ap_port_unlock(ap_port_t *port)
{
    portEXIT_CRITICAL(&port->mux);
}

void ap_port_signal(ap_port_t *port)
{
    xSemaphoreGive(port->space);
}

bool ap_port_wait(ap_port_t *port, uint32_t timeout_ms)
{
    TickType_t ticks;

    if (timeout_ms == UINT32_MAX) {
        ticks = portMAX_DELAY;
    } else {
        ticks = pdMS_TO_TICKS(timeout_ms);
        if (ticks == 0 && timeout_ms > 0) {
            ticks = 1;
        }
    }
    return xSemaphoreTake(port->space, ticks) == pdTRUE;
}

uint64_t ap_port_now_ms(void)
{
    return (uint64_t)esp_timer_get_time() / 1000u;
}

void *ap_port_ring_alloc(size_t bytes)
{
    return heap_caps_malloc_prefer(bytes, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

void ap_port_ring_free(void *mem)
{
    heap_caps_free(mem);
}
