#include "mem_report.h"

#include <inttypes.h>

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

static const char *TAG = "mem";

static bool psram_detected(void)
{
#if CONFIG_SPIRAM
    return esp_psram_is_initialized();
#else
    return false;
#endif
}

void mem_report_boot_info(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    ESP_LOGI(TAG, "chip rev v%d.%d, %d cores, flash %" PRIu32 " KB",
             chip.revision / 100, chip.revision % 100, chip.cores, flash / 1024);
#if CONFIG_SPIRAM
    ESP_LOGI(TAG, "PSRAM support built in; detected: %s, size %u KB",
             psram_detected() ? "yes" : "NO",
             psram_detected() ? (unsigned)(esp_psram_get_size() / 1024) : 0u);
#else
    ESP_LOGI(TAG, "PSRAM support not built in (no-PSRAM configuration)");
#endif
}

void mem_report_log(const char *stage)
{
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG,
             "[%s] internal free %u min %u largest %u | iram32 free %u | psram %s free %u",
             stage,
             (unsigned)heap_caps_get_free_size(caps),
             (unsigned)heap_caps_get_minimum_free_size(caps),
             (unsigned)heap_caps_get_largest_free_block(caps),
             /* 32-bit-only internal RAM (IRAM given to the heap): usable for some allocations only. */
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_32BIT) -
                        heap_caps_get_free_size(caps)),
             psram_detected() ? "yes" : "no",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void report_task(void *arg)
{
    const TickType_t period = pdMS_TO_TICKS((uint32_t)(uintptr_t)arg);
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        vTaskDelayUntil(&last, period);
        mem_report_log("run");
    }
}

void mem_report_start(uint32_t period_ms)
{
    xTaskCreatePinnedToCore(report_task, "mem_report", 3072, (void *)(uintptr_t)period_ms,
                            tskIDLE_PRIORITY + 1, NULL, 0);
}
